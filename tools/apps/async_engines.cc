#include "async_engines.h"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace doll::app {
namespace {

template <class Engine>
struct LoadState {
    std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<Engine> engine;
    int32_t error = int32_t(AiErr::kEngine);
    bool finished = false;

    void complete(std::expected<std::shared_ptr<Engine>, int32_t> loaded) {
        {
            std::lock_guard lk(mu);
            if (loaded) {
                engine = std::move(*loaded);
            } else {
                error = loaded.error();
            }
            finished = true;
        }
        cv.notify_all();
    }

    std::expected<std::shared_ptr<Engine>, int32_t> wait() {
        std::unique_lock lk(mu);
        cv.wait(lk, [this] { return finished; });
        if (!engine) return std::unexpected(error);
        return engine;
    }
};

template <class Engine, class Loader>
std::shared_ptr<LoadState<Engine>> begin_load(Loader loader) {
    auto state = std::make_shared<LoadState<Engine>>();
    try {
        std::thread([state, loader = std::move(loader)]() mutable {
            auto loaded = std::expected<std::shared_ptr<Engine>, int32_t>(
                std::unexpect, int32_t(AiErr::kEngine));
            try {
                if (loader) loaded = loader();
            } catch (...) {
                loaded = std::unexpected(int32_t(AiErr::kEngine));
            }
            state->complete(std::move(loaded));
        }).detach();
    } catch (...) {
        state->complete(std::unexpected(int32_t(AiErr::kEngine)));
    }
    return state;
}

class AsyncAsrEngine final : public AsrEngine {
public:
    explicit AsyncAsrEngine(std::shared_ptr<LoadState<AsrEngine>> state)
        : state_(std::move(state)) {}

    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte> pcm,
                                              const AudioFormat& fmt) override {
        auto loaded = state_->wait();
        if (!loaded) return std::unexpected(loaded.error());
        return (*loaded)->decode(pcm, fmt);
    }

private:
    std::shared_ptr<LoadState<AsrEngine>> state_;
};

class AsyncTtsEngine final : public TtsEngine {
public:
    explicit AsyncTtsEngine(std::shared_ptr<LoadState<TtsEngine>> state)
        : state_(std::move(state)) {}

    AudioFormat format() const override {
        auto loaded = state_->wait();
        if (!loaded) return AudioFormat{};
        return (*loaded)->format();
    }

    std::expected<void, int32_t> synthesize(std::string_view text, const TtsSpec& spec,
                                            const TtsBlockSink& emit) override {
        auto loaded = state_->wait();
        if (!loaded) return std::unexpected(loaded.error());
        return (*loaded)->synthesize(text, spec, emit);
    }

private:
    std::shared_ptr<LoadState<TtsEngine>> state_;
};

}

std::shared_ptr<AsrEngine> start_async_asr(AsrLoader loader) {
    return std::make_shared<AsyncAsrEngine>(begin_load<AsrEngine>(std::move(loader)));
}

std::shared_ptr<TtsEngine> start_async_tts(TtsLoader loader) {
    return std::make_shared<AsyncTtsEngine>(begin_load<TtsEngine>(std::move(loader)));
}

}
