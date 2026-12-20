#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <expected>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ai.h"
#include "async_engines.h"

namespace {

constexpr auto kWait = std::chrono::milliseconds(2000);
constexpr auto kBarrierTimeout = std::chrono::milliseconds(1000);
constexpr auto kStressWait = std::chrono::milliseconds(5000);
constexpr uint32_t kParallelSeed = 20261218u;
constexpr uint32_t kStressSeed = 20261219u;
constexpr int kParallelPerKind = 32;
constexpr int kTotalParallelLoaders = kParallelPerKind * 2;
constexpr int kStressWaiters = 64;
constexpr int kCallsPerWaiter = 256;
constexpr int kTotalStressCalls = kStressWaiters * kCallsPerWaiter;
constexpr uint32_t kJitterMicros = 2000;
constexpr uint32_t kModelRate = 16000;
constexpr uint32_t kNativeRate = 22050;
constexpr uint16_t kChannels = 1;
constexpr uint16_t kBitsPerSample = 16;
constexpr uint32_t kRoute = 7;
constexpr float kConfidence = 0.9f;
constexpr float kEchoConfidence = 1.0f;
constexpr size_t kFakePcmBytes = 4;
constexpr int32_t kLoadError = int32_t(AiErr::kBroken);
constexpr std::string_view kRecognizedText = "识别完成";
constexpr std::string_view kTtsText = "你好";
constexpr std::string_view kEchoPrefix = "echo:";
constexpr AudioFormat kInputFormat{kModelRate, kChannels, kBitsPerSample, 0};

template <class Pred>
bool wait_until(Pred pred, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

struct LoadGate {
    std::mutex mu;
    std::condition_variable cv;
    bool started = false;
    bool released = false;

    void mark_started() {
        {
            std::lock_guard lk(mu);
            started = true;
        }
        cv.notify_all();
    }
    bool wait_started(std::chrono::milliseconds timeout) {
        std::unique_lock lk(mu);
        return cv.wait_for(lk, timeout, [this] { return started; });
    }
    void wait_release() {
        std::unique_lock lk(mu);
        cv.wait(lk, [this] { return released; });
    }
    void release() {
        {
            std::lock_guard lk(mu);
            released = true;
        }
        cv.notify_all();
    }
};

struct ArrivalBarrier {
    std::mutex mu;
    std::condition_variable cv;
    int arrived = 0;
    bool aborted = false;

    bool arrive_and_wait(int expected, std::chrono::milliseconds timeout) {
        std::unique_lock lk(mu);
        ++arrived;
        cv.notify_all();
        const bool reached =
            cv.wait_for(lk, timeout, [this, expected] { return arrived >= expected || aborted; });
        if (!reached) {
            aborted = true;
            cv.notify_all();
        }
        return reached && !aborted && arrived >= expected;
    }
};

struct FakeAsr : AsrEngine {
    std::atomic<int> calls{0};

    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte>,
                                              const AudioFormat&) override {
        calls.fetch_add(1);
        return AsrDecoded{std::string(kRecognizedText), kConfidence};
    }
};

struct FakeTts : TtsEngine {
    mutable std::atomic<int> format_calls{0};
    std::atomic<int> synth_calls{0};

    AudioFormat format() const override {
        format_calls.fetch_add(1);
        return AudioFormat{kNativeRate, kChannels, kBitsPerSample, 0};
    }

    std::expected<void, int32_t> synthesize(std::string_view, const TtsSpec&,
                                            const TtsBlockSink& emit) override {
        synth_calls.fetch_add(1);
        TtsBlock block;
        block.pcm.assign(kFakePcmBytes, std::byte{0x2a});
        block.is_final = true;
        emit(std::move(block));
        return {};
    }
};

struct EchoAsr : AsrEngine {
    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte> pcm,
                                              const AudioFormat&) override {
        if (pcm.size() < sizeof(uint32_t))
            return std::unexpected(int32_t(AiErr::kBadStream));
        uint32_t id = 0;
        std::memcpy(&id, pcm.data(), sizeof(id));
        return AsrDecoded{std::string(kEchoPrefix) + std::to_string(id), kEchoConfidence};
    }
};

using AsrExpected = std::expected<std::shared_ptr<AsrEngine>, int32_t>;
using TtsExpected = std::expected<std::shared_ptr<TtsEngine>, int32_t>;

}

TEST_CASE("06：异步 ASR 启动不等待加载线程完成", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<LoadGate> gate;
        std::shared_ptr<FakeAsr> engine;
        std::shared_ptr<AsrEngine> wrapper;
        bool loader_started = false;
        bool start_returned_before_release = false;
        bool wrapper_created = false;
    };

    auto build_pending_loader = [] {
        auto fx = std::make_unique<Fx>();
        fx->gate = std::make_shared<LoadGate>();
        fx->engine = std::make_shared<FakeAsr>();
        return fx;
    };
    auto run_start_while_pending = [](Fx& fx) {
        std::promise<void> start_done;
        std::future<void> start_future = start_done.get_future();
        std::thread starter([&] {
            fx.wrapper = doll::app::start_async_asr(
                [gate = fx.gate, engine = fx.engine]() -> AsrExpected {
                    gate->mark_started();
                    gate->wait_release();
                    return std::shared_ptr<AsrEngine>(engine);
                });
            start_done.set_value();
        });
        fx.loader_started = fx.gate->wait_started(kWait);
        fx.start_returned_before_release =
            start_future.wait_for(kWait) == std::future_status::ready;
        fx.gate->release();
        starter.join();
        fx.wrapper_created = fx.wrapper != nullptr;
    };
    auto expect_start_nonblocking = [](const Fx& fx) {
        INFO("等待加载线程进入上限 " << kWait.count() << "ms");
        REQUIRE(fx.loader_started);
        REQUIRE(fx.start_returned_before_release);
        REQUIRE(fx.wrapper_created);
    };

    auto fx = build_pending_loader();
    run_start_while_pending(*fx);
    expect_start_nonblocking(*fx);
}

TEST_CASE("06：异步 ASR 加载完成前不调用底层引擎，完成后只调用一次", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<LoadGate> gate;
        std::shared_ptr<FakeAsr> engine;
        std::shared_ptr<AsrEngine> wrapper;
        bool loader_started = false;
        bool decode_entered = false;
        int calls_before_release = -1;
        int calls_after_release = 0;
    };

    auto build_gated_loader = [] {
        auto fx = std::make_unique<Fx>();
        fx->gate = std::make_shared<LoadGate>();
        fx->engine = std::make_shared<FakeAsr>();
        return fx;
    };
    auto run_decode_before_ready = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_asr(
            [gate = fx.gate, engine = fx.engine]() -> AsrExpected {
                gate->mark_started();
                gate->wait_release();
                return std::shared_ptr<AsrEngine>(engine);
            });
        fx.loader_started = fx.gate->wait_started(kWait);
        std::promise<void> entered_promise;
        std::future<void> entered_future = entered_promise.get_future();
        std::thread worker([&] {
            entered_promise.set_value();
            const std::vector<std::byte> pcm(kFakePcmBytes);
            (void)fx.wrapper->decode(pcm, kInputFormat);
        });
        fx.decode_entered = entered_future.wait_for(kWait) == std::future_status::ready;
        fx.calls_before_release = fx.engine->calls.load();
        fx.gate->release();
        worker.join();
        fx.calls_after_release = fx.engine->calls.load();
    };
    auto expect_waited_for_engine = [](const Fx& fx) {
        INFO("等待加载线程与 decode 进入上限 " << kWait.count() << "ms");
        REQUIRE(fx.loader_started);
        REQUIRE(fx.decode_entered);
        REQUIRE(fx.calls_before_release == 0);
        REQUIRE(fx.calls_after_release == 1);
    };

    auto fx = build_gated_loader();
    run_decode_before_ready(*fx);
    expect_waited_for_engine(*fx);
}

TEST_CASE("06：异步 ASR 加载完成后 decode 转发并返回文字", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<FakeAsr> engine;
        std::shared_ptr<AsrEngine> wrapper;
        bool decode_ok = false;
        std::string text;
        float confidence = 0.0f;
        int calls = 0;
    };

    auto build_fake_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->engine = std::make_shared<FakeAsr>();
        return fx;
    };
    auto run_decode = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_asr(
            [engine = fx.engine]() -> AsrExpected {
                return std::shared_ptr<AsrEngine>(engine);
            });
        const std::vector<std::byte> pcm(kFakePcmBytes);
        auto result = fx.wrapper->decode(pcm, kInputFormat);
        if (result) {
            fx.decode_ok = true;
            fx.text = result->text;
            fx.confidence = result->confidence;
        }
        fx.calls = fx.engine->calls.load();
    };
    auto expect_forwarded_decode = [](const Fx& fx) {
        REQUIRE(fx.decode_ok);
        REQUIRE(fx.text == kRecognizedText);
        REQUIRE(fx.confidence == kConfidence);
        REQUIRE(fx.calls == 1);
    };

    auto fx = build_fake_engine();
    run_decode(*fx);
    expect_forwarded_decode(*fx);
}

TEST_CASE("06：异步 TTS 加载完成前不调用底层引擎，完成后只调用一次", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<LoadGate> gate;
        std::shared_ptr<FakeTts> engine;
        std::shared_ptr<TtsEngine> wrapper;
        bool loader_started = false;
        bool format_entered = false;
        int calls_before_release = -1;
        int calls_after_release = 0;
    };

    auto build_gated_loader = [] {
        auto fx = std::make_unique<Fx>();
        fx->gate = std::make_shared<LoadGate>();
        fx->engine = std::make_shared<FakeTts>();
        return fx;
    };
    auto run_format_before_ready = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_tts(
            [gate = fx.gate, engine = fx.engine]() -> TtsExpected {
                gate->mark_started();
                gate->wait_release();
                return std::shared_ptr<TtsEngine>(engine);
            });
        fx.loader_started = fx.gate->wait_started(kWait);
        std::promise<void> entered_promise;
        std::future<void> entered_future = entered_promise.get_future();
        std::thread worker([&] {
            entered_promise.set_value();
            (void)fx.wrapper->format();
        });
        fx.format_entered = entered_future.wait_for(kWait) == std::future_status::ready;
        fx.calls_before_release = fx.engine->format_calls.load();
        fx.gate->release();
        worker.join();
        fx.calls_after_release = fx.engine->format_calls.load();
    };
    auto expect_waited_for_engine = [](const Fx& fx) {
        INFO("等待加载线程与 format 进入上限 " << kWait.count() << "ms");
        REQUIRE(fx.loader_started);
        REQUIRE(fx.format_entered);
        REQUIRE(fx.calls_before_release == 0);
        REQUIRE(fx.calls_after_release == 1);
    };

    auto fx = build_gated_loader();
    run_format_before_ready(*fx);
    expect_waited_for_engine(*fx);
}

TEST_CASE("06：异步 TTS 加载完成后 format 返回原生格式", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<FakeTts> engine;
        std::shared_ptr<TtsEngine> wrapper;
        AudioFormat format{};
        int calls = 0;
    };

    auto build_fake_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->engine = std::make_shared<FakeTts>();
        return fx;
    };
    auto run_format = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_tts(
            [engine = fx.engine]() -> TtsExpected {
                return std::shared_ptr<TtsEngine>(engine);
            });
        fx.format = fx.wrapper->format();
        fx.calls = fx.engine->format_calls.load();
    };
    auto expect_native_format = [](const Fx& fx) {
        REQUIRE(fx.format.sample_rate == kNativeRate);
        REQUIRE(fx.format.channels == kChannels);
        REQUIRE(fx.format.bits_per_sample == kBitsPerSample);
        REQUIRE(fx.calls == 1);
    };

    auto fx = build_fake_engine();
    run_format(*fx);
    expect_native_format(*fx);
}

TEST_CASE("06：异步 TTS 加载完成后 synthesize 转发出块", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<FakeTts> engine;
        std::shared_ptr<TtsEngine> wrapper;
        bool synth_ok = false;
        size_t blocks = 0;
        size_t block_bytes = 0;
        int calls = 0;
    };

    auto build_fake_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->engine = std::make_shared<FakeTts>();
        return fx;
    };
    auto run_synth = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_tts(
            [engine = fx.engine]() -> TtsExpected {
                return std::shared_ptr<TtsEngine>(engine);
            });
        const TtsSpec spec{kRoute, kInputFormat, {}};
        size_t blocks = 0;
        size_t block_bytes = 0;
        auto result = fx.wrapper->synthesize(kTtsText, spec, [&](TtsBlock&& block) {
            ++blocks;
            block_bytes += block.pcm.size();
            return true;
        });
        fx.blocks = blocks;
        fx.block_bytes = block_bytes;
        fx.synth_ok = static_cast<bool>(result);
        fx.calls = fx.engine->synth_calls.load();
    };
    auto expect_forwarded_blocks = [](const Fx& fx) {
        REQUIRE(fx.synth_ok);
        REQUIRE(fx.blocks == 1);
        REQUIRE(fx.block_bytes == kFakePcmBytes);
        REQUIRE(fx.calls == 1);
    };

    auto fx = build_fake_engine();
    run_synth(*fx);
    expect_forwarded_blocks(*fx);
}

TEST_CASE("06：异步 ASR 加载失败时 decode 返回加载错误", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<FakeAsr> engine;
        std::shared_ptr<AsrEngine> wrapper;
        std::expected<AsrDecoded, int32_t> result = AsrDecoded{};
        int calls = 0;
    };

    auto build_fake_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->engine = std::make_shared<FakeAsr>();
        return fx;
    };
    auto run_decode_with_failed_load = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_asr(
            []() -> AsrExpected { return std::unexpected(kLoadError); });
        const std::vector<std::byte> pcm(kFakePcmBytes);
        fx.result = fx.wrapper->decode(pcm, kInputFormat);
        fx.calls = fx.engine->calls.load();
    };
    auto expect_load_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.result.has_value());
        REQUIRE(fx.result.error() == kLoadError);
        REQUIRE(fx.calls == 0);
    };

    auto fx = build_fake_engine();
    run_decode_with_failed_load(*fx);
    expect_load_error(*fx);
}

TEST_CASE("06：异步 ASR 空加载器按 kEngine 失败", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<AsrEngine> wrapper;
        std::expected<AsrDecoded, int32_t> result = AsrDecoded{};
    };

    auto build_empty_fixture = [] { return std::make_unique<Fx>(); };
    auto run_decode_with_empty_loader = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_asr(doll::app::AsrLoader{});
        const std::vector<std::byte> pcm(kFakePcmBytes);
        fx.result = fx.wrapper->decode(pcm, kInputFormat);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.result.has_value());
        REQUIRE(fx.result.error() == int32_t(AiErr::kEngine));
    };

    auto fx = build_empty_fixture();
    run_decode_with_empty_loader(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：异步 ASR 加载器抛异常时 decode 返回 kEngine", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<AsrEngine> wrapper;
        std::expected<AsrDecoded, int32_t> result = AsrDecoded{};
    };

    auto build_empty_fixture = [] { return std::make_unique<Fx>(); };
    auto run_decode_with_throwing_loader = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_asr([]() -> AsrExpected {
            throw std::runtime_error("loader failed");
        });
        const std::vector<std::byte> pcm(kFakePcmBytes);
        fx.result = fx.wrapper->decode(pcm, kInputFormat);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.result.has_value());
        REQUIRE(fx.result.error() == int32_t(AiErr::kEngine));
    };

    auto fx = build_empty_fixture();
    run_decode_with_throwing_loader(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：异步 TTS 加载失败时 synthesize 返回加载错误且不出块", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<FakeTts> engine;
        std::shared_ptr<TtsEngine> wrapper;
        bool synth_ok = true;
        int32_t error = 0;
        size_t blocks = 0;
        int calls = 0;
    };

    auto build_fake_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->engine = std::make_shared<FakeTts>();
        return fx;
    };
    auto run_synth_with_failed_load = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_tts(
            []() -> TtsExpected { return std::unexpected(kLoadError); });
        const TtsSpec spec{kRoute, kInputFormat, {}};
        auto result = fx.wrapper->synthesize(kTtsText, spec, [&](TtsBlock&&) {
            ++fx.blocks;
            return true;
        });
        fx.synth_ok = static_cast<bool>(result);
        if (!result) fx.error = result.error();
        fx.calls = fx.engine->synth_calls.load();
    };
    auto expect_tts_load_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.synth_ok);
        REQUIRE(fx.error == kLoadError);
        REQUIRE(fx.blocks == 0);
        REQUIRE(fx.calls == 0);
    };

    auto fx = build_fake_engine();
    run_synth_with_failed_load(*fx);
    expect_tts_load_error(*fx);
}

TEST_CASE("06：异步 TTS 加载失败时 format 返回空格式", "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<FakeTts> engine;
        std::shared_ptr<TtsEngine> wrapper;
        AudioFormat format{kModelRate, kChannels, kBitsPerSample, 0};
        int calls = 0;
    };

    auto build_fake_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->engine = std::make_shared<FakeTts>();
        return fx;
    };
    auto run_format_with_failed_load = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_tts(
            []() -> TtsExpected { return std::unexpected(kLoadError); });
        fx.format = fx.wrapper->format();
        fx.calls = fx.engine->format_calls.load();
    };
    auto expect_empty_format = [](const Fx& fx) {
        REQUIRE(fx.format.sample_rate == 0);
        REQUIRE(fx.format.channels == 0);
        REQUIRE(fx.format.bits_per_sample == 0);
        REQUIRE(fx.format.period_frames == 0);
        REQUIRE(fx.calls == 0);
    };

    auto fx = build_fake_engine();
    run_format_with_failed_load(*fx);
    expect_empty_format(*fx);
}

TEST_CASE("06：ASR/TTS 各 32 路异步加载并行启动，互不等待（seed=20261218）",
          "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<ArrivalBarrier> barrier;
        std::shared_ptr<FakeAsr> asr_engine;
        std::shared_ptr<FakeTts> tts_engine;
        std::shared_ptr<std::atomic<int>> passed;
        std::shared_ptr<std::atomic<int>> finished;
        std::vector<std::shared_ptr<AsrEngine>> asr_wrappers;
        std::vector<std::shared_ptr<TtsEngine>> tts_wrappers;
        bool all_finished = false;
        bool wrappers_created = false;
        int passed_count = 0;
        int finished_count = 0;
    };

    auto build_shared_barrier = [] {
        auto fx = std::make_unique<Fx>();
        fx->barrier = std::make_shared<ArrivalBarrier>();
        fx->asr_engine = std::make_shared<FakeAsr>();
        fx->tts_engine = std::make_shared<FakeTts>();
        fx->passed = std::make_shared<std::atomic<int>>(0);
        fx->finished = std::make_shared<std::atomic<int>>(0);
        return fx;
    };
    auto run_start_all_loaders = [](Fx& fx) {
        fx.asr_wrappers.reserve(kParallelPerKind);
        fx.tts_wrappers.reserve(kParallelPerKind);
        for (int i = 0; i < kParallelPerKind; ++i) {
            const uint32_t seed = kParallelSeed + uint32_t(i);
            fx.asr_wrappers.push_back(doll::app::start_async_asr(
                [barrier = fx.barrier, engine = fx.asr_engine, passed = fx.passed,
                 finished = fx.finished, seed]() -> AsrExpected {
                    std::mt19937 rng(seed);
                    std::this_thread::sleep_for(
                        std::chrono::microseconds(rng() % kJitterMicros));
                    if (barrier->arrive_and_wait(kTotalParallelLoaders, kBarrierTimeout))
                        passed->fetch_add(1);
                    finished->fetch_add(1);
                    return std::shared_ptr<AsrEngine>(engine);
                }));
            const uint32_t tts_seed = kParallelSeed + uint32_t(kParallelPerKind + i);
            fx.tts_wrappers.push_back(doll::app::start_async_tts(
                [barrier = fx.barrier, engine = fx.tts_engine, passed = fx.passed,
                 finished = fx.finished, tts_seed]() -> TtsExpected {
                    std::mt19937 rng(tts_seed);
                    std::this_thread::sleep_for(
                        std::chrono::microseconds(rng() % kJitterMicros));
                    if (barrier->arrive_and_wait(kTotalParallelLoaders, kBarrierTimeout))
                        passed->fetch_add(1);
                    finished->fetch_add(1);
                    return std::shared_ptr<TtsEngine>(engine);
                }));
        }
        fx.all_finished = wait_until(
            [&] { return fx.finished->load() == kTotalParallelLoaders; }, kStressWait);
        fx.passed_count = fx.passed->load();
        fx.finished_count = fx.finished->load();
        bool wrappers_ok = fx.asr_wrappers.size() == size_t(kParallelPerKind) &&
                           fx.tts_wrappers.size() == size_t(kParallelPerKind);
        for (const auto& wrapper : fx.asr_wrappers)
            wrappers_ok = wrappers_ok && wrapper != nullptr;
        for (const auto& wrapper : fx.tts_wrappers)
            wrappers_ok = wrappers_ok && wrapper != nullptr;
        fx.wrappers_created = wrappers_ok;
    };
    auto expect_parallel_start = [](const Fx& fx) {
        INFO("并行加载 seed=" << kParallelSeed << " 等待上限 " << kStressWait.count() << "ms");
        REQUIRE(fx.all_finished);
        REQUIRE(fx.wrappers_created);
        REQUIRE(fx.passed_count == kTotalParallelLoaders);
        REQUIRE(fx.finished_count == kTotalParallelLoaders);
    };

    auto fx = build_shared_barrier();
    run_start_all_loaders(*fx);
    expect_parallel_start(*fx);
}

TEST_CASE("06：异步 ASR 64 线程 × 256 次并发 decode 全量转发（seed=20261219）",
          "[06][pure][async]") {
    struct Fx {
        std::shared_ptr<LoadGate> gate;
        std::shared_ptr<EchoAsr> engine;
        std::shared_ptr<AsrEngine> wrapper;
        std::atomic<int> entered{0};
        std::atomic<int> successes{0};
        std::atomic<int> failures{0};
        std::atomic<int> finished_workers{0};
        bool loader_started = false;
        bool all_entered = false;
        bool all_finished = false;
        int success_count = 0;
        int failure_count = 0;
    };

    auto build_gated_loader = [] {
        auto fx = std::make_unique<Fx>();
        fx->gate = std::make_shared<LoadGate>();
        fx->engine = std::make_shared<EchoAsr>();
        return fx;
    };
    auto run_concurrent_decode = [](Fx& fx) {
        fx.wrapper = doll::app::start_async_asr(
            [gate = fx.gate, engine = fx.engine]() -> AsrExpected {
                gate->mark_started();
                gate->wait_release();
                return std::shared_ptr<AsrEngine>(engine);
            });
        fx.loader_started = fx.gate->wait_started(kWait);
        std::vector<std::thread> workers;
        workers.reserve(kStressWaiters);
        for (int i = 0; i < kStressWaiters; ++i) {
            workers.emplace_back([&fx, i] {
                std::mt19937 rng(kStressSeed + uint32_t(i));
                std::this_thread::sleep_for(std::chrono::microseconds(rng() % kJitterMicros));
                fx.entered.fetch_add(1);
                for (int j = 0; j < kCallsPerWaiter; ++j) {
                    const uint32_t id = uint32_t(i * kCallsPerWaiter + j);
                    std::array<std::byte, sizeof(id)> pcm{};
                    std::memcpy(pcm.data(), &id, sizeof(id));
                    if ((rng() & 7u) == 0) std::this_thread::yield();
                    auto result = fx.wrapper->decode(
                        std::span<const std::byte>(pcm.data(), pcm.size()), kInputFormat);
                    const std::string expected = std::string(kEchoPrefix) + std::to_string(id);
                    if (result && result->text == expected)
                        fx.successes.fetch_add(1);
                    else
                        fx.failures.fetch_add(1);
                }
                fx.finished_workers.fetch_add(1);
            });
        }
        fx.all_entered =
            wait_until([&] { return fx.entered.load() == kStressWaiters; }, kStressWait);
        fx.gate->release();
        fx.all_finished = wait_until(
            [&] { return fx.finished_workers.load() == kStressWaiters; }, kStressWait);
        for (std::thread& worker : workers) worker.join();
        fx.success_count = fx.successes.load();
        fx.failure_count = fx.failures.load();
    };
    auto expect_all_forwarded = [](const Fx& fx) {
        INFO("并发加载 seed=" << kStressSeed << "，期望调用数 " << kTotalStressCalls
                              << "，等待上限 " << kStressWait.count() << "ms");
        REQUIRE(fx.loader_started);
        REQUIRE(fx.all_entered);
        REQUIRE(fx.all_finished);
        REQUIRE(fx.success_count == kTotalStressCalls);
        REQUIRE(fx.failure_count == 0);
    };

    auto fx = build_gated_loader();
    run_concurrent_decode(*fx);
    expect_all_forwarded(*fx);
}
