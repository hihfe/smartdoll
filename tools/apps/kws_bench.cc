// ===== kws_bench.cc：唤醒词单点基准（模型加载 / 逐拍 RTF / 命中序列 / 峰值 RSS） =====
// 不接 01/02/04 链路：按 20ms 一拍喂 WAV，统计处理耗时与命中。
// 输入 WAV 必须 16k/mono/16bit PCM；RTF = 处理耗时 / 音频时长。
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "ai.h"
#include "audio/wav_io.h"
#include "sherpa_pick.h"

namespace {

struct Args {
    std::string kws_dir;
    std::string keywords;
    float threshold = 0.25f;
    float score = 1.0f;
    std::vector<std::string> wavs;
};

const char* const kUsage =
    "usage: doll-kws-bench --kws-dir <dir> [--keywords <file>]\n"
    "                       [--threshold <f>] [--score <f>] <wav>...\n"
    "env:   DOLL_KWS_DIR / DOLL_KWS_KEYWORDS（兜底）\n"
    "output: model_dir= / load_ms= / wav=… dur_s=… accept_ms=… rtf=… hits=… /\n"
    "        peak_rss_kb= —— 退出码 0 = 全部成功\n";

bool take_value(int argc, char** argv, int& i, std::string& out) {
    if (i + 1 >= argc) return false;
    out = argv[++i];
    return true;
}

bool take_float(int argc, char** argv, int& i, float& out) {
    if (i + 1 >= argc) return false;
    char* end = nullptr;
    const float value = std::strtof(argv[++i], &end);
    if (end == argv[i] || *end != '\0') return false;
    out = value;
    return true;
}

int parse_args(int argc, char** argv, Args& args) {
    if (const char* env = std::getenv("DOLL_KWS_DIR")) args.kws_dir = env;
    if (const char* env = std::getenv("DOLL_KWS_KEYWORDS")) args.keywords = env;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--kws-dir") {
            if (!take_value(argc, argv, i, args.kws_dir)) return 2;
        } else if (arg == "--keywords") {
            if (!take_value(argc, argv, i, args.keywords)) return 2;
        } else if (arg == "--threshold") {
            if (!take_float(argc, argv, i, args.threshold)) return 2;
        } else if (arg == "--score") {
            if (!take_float(argc, argv, i, args.score)) return 2;
        } else if (arg == "--help" || arg == "-h") {
            std::fputs(kUsage, stderr);
            return 0;
        } else if (!arg.empty() && arg.front() == '-') {
            std::fprintf(stderr, "doll-kws-bench: 未知参数 %s\n", argv[i]);
            return 2;
        } else {
            args.wavs.emplace_back(arg);
        }
    }
    if (args.kws_dir.empty() || args.wavs.empty()) return 2;
    return -1;
}

long peak_rss_kb() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("VmHWM:", 0) == 0) return std::strtol(line.c_str() + 6, nullptr, 10);
    }
    return -1;
}

long elapsed_ms(std::chrono::steady_clock::time_point from,
                std::chrono::steady_clock::time_point to) {
    return long(std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
}

}  // namespace

int main(int argc, char** argv) {
    Args args;
    const int parse = parse_args(argc, argv, args);
    if (parse >= 0) {
        if (parse == 2) std::fputs(kUsage, stderr);
        return parse;
    }

    const doll::app::KwsPick pick = doll::app::pick_kws(args.kws_dir, args.keywords);
    if (!pick.error.empty()) {
        std::fprintf(stderr, "doll-kws-bench: %s\n", pick.error.c_str());
        return 1;
    }
    SherpaKwsConfig cfg = pick.cfg;
    cfg.keywords_threshold = args.threshold;
    cfg.keywords_score = args.score;

    const auto t_load0 = std::chrono::steady_clock::now();
    auto engine = ai::make_sherpa_kws(cfg);
    const long load_ms = elapsed_ms(t_load0, std::chrono::steady_clock::now());
    if (!engine) {
        std::fprintf(stderr, "doll-kws-bench: 引擎不可用（kEngine：未编译 sherpa 或模型装载失败）\n");
        return 1;
    }

    std::printf("model_dir=%s\n", args.kws_dir.c_str());
    std::printf("load_ms=%ld\n", load_ms);

    int failures = 0;
    for (const std::string& path : args.wavs) {
        AudioFormat fmt{};
        auto pcm = doll::audio::read_all(path, &fmt);
        if (!pcm) {
            std::fprintf(stderr, "doll-kws-bench: %s 不是 16k/mono/16bit PCM WAV\n", path.c_str());
            ++failures;
            continue;
        }
        const double bytes_per_s =
            double(fmt.sample_rate) * fmt.channels * (fmt.bits_per_sample / 8);
        const double dur_s = bytes_per_s > 0 ? double(pcm->size()) / bytes_per_s : 0.0;
        const size_t chunk_bytes =
            size_t(fmt.sample_rate / 50) * fmt.channels * (fmt.bits_per_sample / 8);

        size_t hits = 0;
        std::string words;
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t offset = 0; offset < pcm->size(); offset += chunk_bytes) {
            const size_t count = std::min(chunk_bytes, pcm->size() - offset);
            const std::span<const std::byte> chunk(
                reinterpret_cast<const std::byte*>(pcm->data() + offset), count);
            auto hit = (*engine)->accept(chunk, fmt);
            if (!hit) {
                std::fprintf(stderr, "doll-kws-bench: %s 推理失败（AiErr %d）\n", path.c_str(),
                             hit.error());
                ++failures;
                break;
            }
            if (*hit) {
                ++hits;
                if (!words.empty()) words += ",";
                words += (*hit)->keyword;
                (*engine)->reset();
            }
        }
        const long accept_ms = elapsed_ms(t0, std::chrono::steady_clock::now());
        const double rtf = dur_s > 0 ? double(accept_ms) / (dur_s * 1000.0) : 0.0;
        std::printf("wav=%s dur_s=%.3f accept_ms=%ld rtf=%.3f hits=%zu words=%s\n", path.c_str(),
                    dur_s, accept_ms, rtf, hits, words.c_str());
    }

    std::printf("peak_rss_kb=%ld\n", peak_rss_kb());
    return failures == 0 ? 0 : 1;
}
