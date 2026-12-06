// ===== asr_bench.cc：ASR 单点基准（plan-asr-tts-lite T3.2 的测量内核） =====
// 只做测量，不接 01/02/04 链路：模型加载耗时 / 每条 WAV 的解码耗时与 RTF /
// 进程峰值 RSS（VmHWM）。脚本 tools/bench_sherpa.sh 负责找模型、喂 WAV 与判定 T3.3 预算。
// 输入 WAV 必须 16k/mono/16bit PCM（doc/media.md）；不合规格直接报错，不做重采样。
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
    std::string asr_dir;
    std::string asr_type = "auto";
    std::string tts_dir;
    std::string tts_text = "你好";
    std::vector<std::string> wavs;
};

const char* const kUsage =
    "usage: doll-asr-bench --asr-dir <dir> [--asr-type auto|paraformer|transducer|zipformer_ctc]\n"
    "                       [--tts-dir <dir>] [--tts-text <text>] <wav>...\n"
    "env:   DOLL_SHERPA_ASR_DIR（--asr-dir 兜底）\n"
    "       DOLL_SHERPA_ASR_TYPE（--asr-type 兜底）\n"
    "       DOLL_SHERPA_TTS_DIR（--tts-dir 兜底）\n"
    "output: model_dir= / model_type= / load_ms= / wav=… dur_s=… decode_ms=… rtf=… text=… /\n"
    "        tts_load_ms= / tts_first_block_ms= / tts_total_ms= / tts_bytes= / peak_rss_kb=\n"
    "        —— 退出码 0 = 全部成功\n";

// 解析 argv；返回 0 表示继续，非 0 为退出码（-1 = 继续）。
int parse_args(int argc, char** argv, Args& args) {
    if (const char* env_dir = std::getenv("DOLL_SHERPA_ASR_DIR")) args.asr_dir = env_dir;
    if (const char* env_type = std::getenv("DOLL_SHERPA_ASR_TYPE")) args.asr_type = env_type;
    if (const char* env_tts = std::getenv("DOLL_SHERPA_TTS_DIR")) args.tts_dir = env_tts;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--asr-dir") {
            if (i + 1 >= argc) return 2;
            args.asr_dir = argv[++i];
        } else if (arg == "--asr-type") {
            if (i + 1 >= argc) return 2;
            args.asr_type = argv[++i];
        } else if (arg == "--tts-dir") {
            if (i + 1 >= argc) return 2;
            args.tts_dir = argv[++i];
        } else if (arg == "--tts-text") {
            if (i + 1 >= argc) return 2;
            args.tts_text = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::fputs(kUsage, stderr);
            return 0;
        } else if (!arg.empty() && arg.front() == '-') {
            std::fprintf(stderr, "doll-asr-bench: 未知参数 %s\n", argv[i]);
            return 2;
        } else {
            args.wavs.emplace_back(arg);
        }
    }
    if (args.asr_dir.empty() && args.tts_dir.empty()) return 2;
    if (!args.asr_dir.empty() && args.wavs.empty() && args.tts_dir.empty()) return 2;
    return -1;
}

// /proc/self/status 的 VmHWM（峰值常驻集，kB）；读不到返回 -1。
long peak_rss_kb() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("VmHWM:", 0) == 0) return std::strtol(line.c_str() + 6, nullptr, 10);
    }
    return -1;
}

// 识别文本压成单行输出（metric 行按行解析，不允许多行撕裂）。
std::string one_line(const std::string& text) {
    std::string out = text;
    for (char& ch : out) {
        if (ch == '\n' || ch == '\r') ch = ' ';
    }
    return out;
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

    int failures = 0;
    if (!args.asr_dir.empty()) {
        const doll::app::AsrPick pick = doll::app::pick_asr(args.asr_dir, args.asr_type);
        if (!pick.error.empty()) {
            std::fprintf(stderr, "doll-asr-bench: %s\n", pick.error.c_str());
            return 1;
        }

        const auto t_load0 = std::chrono::steady_clock::now();
        auto engine = ai::make_sherpa_asr(pick.cfg);
        const long load_ms = elapsed_ms(t_load0, std::chrono::steady_clock::now());
        if (!engine) {
            std::fprintf(stderr,
                         "doll-asr-bench: 引擎不可用（kEngine：未编译 sherpa 或模型装载失败）\n");
            return 1;
        }

        std::printf("model_dir=%s\n", args.asr_dir.c_str());
        std::printf("model_type=%s\n", pick.cfg.model_type.c_str());
        std::printf("load_ms=%ld\n", load_ms);

        for (const std::string& path : args.wavs) {
            AudioFormat fmt{};
            auto pcm = doll::audio::read_all(path, &fmt);
            if (!pcm) {
                std::fprintf(stderr, "doll-asr-bench: %s 不是 16k/mono/16bit PCM WAV\n",
                             path.c_str());
                ++failures;
                continue;
            }
            const double bytes_per_s =
                double(fmt.sample_rate) * fmt.channels * (fmt.bits_per_sample / 8);
            const double dur_s = bytes_per_s > 0 ? double(pcm->size()) / bytes_per_s : 0.0;

            const auto t_dec0 = std::chrono::steady_clock::now();
            auto decoded = (*engine)->decode(*pcm, fmt);
            const long decode_ms = elapsed_ms(t_dec0, std::chrono::steady_clock::now());
            if (!decoded) {
                std::fprintf(stderr, "doll-asr-bench: %s 解码失败（AiErr %d）\n", path.c_str(),
                             decoded.error());
                ++failures;
                continue;
            }
            const double rtf = dur_s > 0 ? double(decode_ms) / (dur_s * 1000.0) : 0.0;
            std::printf("wav=%s dur_s=%.3f decode_ms=%ld rtf=%.3f text=%s\n", path.c_str(),
                        dur_s, decode_ms, rtf, one_line(decoded->text).c_str());
        }
    }

    if (!args.tts_dir.empty()) {
        const doll::app::TtsPick pick = doll::app::pick_tts(args.tts_dir);
        if (!pick.error.empty()) {
            std::fprintf(stderr, "doll-asr-bench: %s\n", pick.error.c_str());
            return 1;
        }

        const auto t_tts0 = std::chrono::steady_clock::now();
        auto tts = ai::make_sherpa_tts(pick.cfg);
        const long tts_load_ms = elapsed_ms(t_tts0, std::chrono::steady_clock::now());
        if (!tts) {
            std::fprintf(stderr, "doll-asr-bench: TTS 引擎不可用（kEngine）\n");
            return 1;
        }
        std::printf("tts_model_dir=%s\ntts_load_ms=%ld\n", args.tts_dir.c_str(), tts_load_ms);

        long first_block_ms = -1;
        size_t tts_bytes = 0;
        const auto t_syn = std::chrono::steady_clock::now();
        const TtsSpec spec{0, AudioFormat{16000, 1, 16, 320}, ""};
        auto result = (*tts)->synthesize(args.tts_text, spec, [&](TtsBlock&& block) {
            if (first_block_ms < 0) first_block_ms = elapsed_ms(t_syn, std::chrono::steady_clock::now());
            tts_bytes += block.pcm.size();
            return true;
        });
        const long total_ms = elapsed_ms(t_syn, std::chrono::steady_clock::now());
        if (!result) {
            std::fprintf(stderr, "doll-asr-bench: TTS 合成失败（AiErr %d）\n", result.error());
            ++failures;
        } else {
            std::printf("tts_first_block_ms=%ld tts_total_ms=%ld tts_bytes=%zu\n", first_block_ms,
                        total_ms, tts_bytes);
        }
    }

    const long rss = peak_rss_kb();
    std::printf("peak_rss_kb=%ld\n", rss);
    return failures == 0 ? 0 : 1;
}
