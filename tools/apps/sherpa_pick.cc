#include "sherpa_pick.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <utility>
#include <vector>

namespace doll::app {
namespace {

namespace fs = std::filesystem;

// 目录内按前缀找 .onnx：int8 优先（板端内存），同名族取字典序第一个保证确定性。
std::string find_onnx(const fs::path& dir, const std::string& prefix) {
    std::vector<std::string> int8;
    std::vector<std::string> fp32;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0) continue;
        if (entry.path().extension() != ".onnx") continue;
        (name.find(".int8.") != std::string::npos ? int8 : fp32).push_back(entry.path().string());
    }
    if (!int8.empty()) {
        std::sort(int8.begin(), int8.end());
        return int8.front();
    }
    if (!fp32.empty()) {
        std::sort(fp32.begin(), fp32.end());
        return fp32.front();
    }
    return {};
}

std::string find_file(const fs::path& dir, const std::vector<std::string>& names) {
    for (const std::string& name : names) {
        const fs::path path = dir / name;
        std::error_code ec;
        if (fs::is_regular_file(path, ec)) return path.string();
    }
    return {};
}

std::string find_any_onnx(const fs::path& dir, const std::string& exclude) {
    std::vector<std::string> int8;
    std::vector<std::string> fp32;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        const std::string name = entry.path().filename().string();
        if (entry.path().extension() != ".onnx") continue;
        if (!exclude.empty() && name.find(exclude) != std::string::npos) continue;
        (name.find(".int8.") != std::string::npos ? int8 : fp32).push_back(entry.path().string());
    }
    if (!int8.empty()) {
        std::sort(int8.begin(), int8.end());
        return int8.front();
    }
    if (!fp32.empty()) {
        std::sort(fp32.begin(), fp32.end());
        return fp32.front();
    }
    return {};
}

bool is_known_asr_type(const std::string& type) {
    return type == "paraformer" || type == "transducer" || type == "zipformer_ctc";
}

// 板端线程数可调：默认保持 1，RK3568 这类多核板可用 2~4 提升 TTS/ASR 速度。
int env_threads(const char* name, int fallback) {
    if (const char* env = std::getenv(name)) {
        char* end = nullptr;
        const long value = std::strtol(env, &end, 10);
        if (end != env && value >= 1 && value <= 64) return static_cast<int>(value);
    }
    return fallback;
}

bool pick_matcha_tts(const fs::path& root, TtsPick& pick) {
    const std::string vocoder = find_onnx(root, "vocoder");
    std::string acoustic_model = find_onnx(root, "matcha");
    if (acoustic_model.empty() && !vocoder.empty()) acoustic_model = find_onnx(root, "model");
    if (vocoder.empty() || acoustic_model.empty()) return false;

    pick.cfg.model_type = "matcha";
    pick.cfg.acoustic_model = std::move(acoustic_model);
    pick.cfg.vocoder = vocoder;
    pick.cfg.tokens = find_file(root, {"tokens.txt"});
    if (pick.cfg.tokens.empty()) {
        pick.error = "Matcha TTS 目录缺少 tokens.txt：" + root.string();
        return true;
    }
    pick.cfg.lexicon = find_file(root, {"lexicon.txt"});
    std::error_code ec;
    if (fs::is_directory(root / "dict", ec)) pick.cfg.dict_dir = (root / "dict").string();
    if (fs::is_directory(root / "espeak-ng-data", ec))
        pick.cfg.data_dir = (root / "espeak-ng-data").string();
    return true;
}

void pick_vits_tts(const fs::path& root, TtsPick& pick) {
    pick.cfg.model_type = "vits";
    std::string model = find_file(root, {"vits-zh-hf-fanchen-C.onnx"});
    if (model.empty()) model = find_onnx(root, "vits-aishell3");
    if (model.empty()) model = find_onnx(root, "vits-zh-hf-fanchen");
    if (model.empty()) model = find_onnx(root, "en_US-amy-low");
    if (model.empty()) model = find_onnx(root, "vits");
    if (model.empty()) model = find_onnx(root, "model");
    if (model.empty()) model = find_onnx(root, "zh_CN");   // Piper 中文
    if (model.empty()) model = find_onnx(root, "piper");
    if (model.empty()) model = find_any_onnx(root, "vocoder");
    if (model.empty()) {
        pick.error = "TTS 目录缺少 .onnx 模型：" + root.string();
        return;
    }

    pick.cfg.model = std::move(model);
    pick.cfg.tokens = find_file(root, {"tokens.txt"});
    if (pick.cfg.tokens.empty()) {
        pick.error = "TTS 目录缺少 tokens.txt：" + root.string();
        return;
    }
    pick.cfg.lexicon = find_file(root, {"lexicon.txt"});
    std::error_code ec;
    if (fs::is_directory(root / "dict", ec)) pick.cfg.dict_dir = (root / "dict").string();
    if (fs::is_directory(root / "espeak-ng-data", ec))
        pick.cfg.data_dir = (root / "espeak-ng-data").string();
}

}  // namespace

AsrPick pick_asr(const std::string& dir, const std::string& model_type) {
    AsrPick pick;
    pick.cfg.num_threads = env_threads("DOLL_SHERPA_ASR_THREADS", pick.cfg.num_threads);
    const fs::path root(dir);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        pick.error = "ASR 目录不存在：" + dir;
        return pick;
    }

    const std::string type = model_type.empty() ? "auto" : model_type;
    if (type != "auto" && !is_known_asr_type(type)) {
        pick.error = "未知 ASR 模型族：" + type + "（可选 auto|paraformer|transducer|zipformer_ctc）";
        return pick;
    }

    pick.cfg.tokens = find_file(root, {"tokens.txt"});
    if (pick.cfg.tokens.empty()) {
        pick.error = "ASR 目录缺少 tokens.txt：" + dir;
        return pick;
    }

    const std::string encoder = find_onnx(root, "encoder");
    const std::string decoder = find_onnx(root, "decoder");
    const std::string joiner = find_onnx(root, "joiner");
    const std::string single = find_onnx(root, "model");

    std::string resolved = type;
    if (resolved == "auto") {
        resolved = (!encoder.empty() && !decoder.empty() && !joiner.empty()) ? "transducer"
                 : (!single.empty())                                ? "paraformer"
                                                                    : "";
    }
    if (resolved.empty()) {
        pick.error = "ASR 目录无法识别模型族（需要 encoder*/decoder*/joiner* 或 model*.onnx）：" + dir;
        return pick;
    }

    if (resolved == "transducer") {
        if (encoder.empty() || decoder.empty() || joiner.empty()) {
            pick.error = "ASR transducer 目录缺少 encoder*/decoder*/joiner*.onnx：" + dir;
            return pick;
        }
        pick.cfg.model_type = "transducer";
        pick.cfg.encoder = encoder;
        pick.cfg.decoder = decoder;
        pick.cfg.joiner = joiner;
        return pick;
    }

    if (single.empty()) {
        pick.error = "ASR " + resolved + " 目录缺少 model*.onnx：" + dir;
        return pick;
    }
    pick.cfg.model_type = resolved;
    pick.cfg.model = single;
    return pick;
}

TtsPick pick_tts(const std::string& dir) {
    TtsPick pick;
    // TTS 是计算密集路径；多核板默认用 1~4 线程，单核/无探测时退回 1。
    const unsigned cpu_count = std::thread::hardware_concurrency();
    const int default_threads =
        static_cast<int>(cpu_count == 0 ? 1u : (cpu_count < 4u ? cpu_count : 4u));
    pick.cfg.num_threads = env_threads("DOLL_SHERPA_TTS_THREADS", default_threads);

    const fs::path root(dir);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        pick.error = "TTS 目录不存在：" + dir;
        return pick;
    }

    if (pick_matcha_tts(root, pick)) return pick;
    pick_vits_tts(root, pick);
    return pick;
}

KwsPick pick_kws(const std::string& dir, const std::string& keywords_file,
                 const std::string& keywords_buf) {
    KwsPick pick;
    pick.cfg.num_threads = env_threads("DOLL_KWS_THREADS", pick.cfg.num_threads);
    const fs::path root(dir);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        pick.error = "KWS 目录不存在：" + dir;
        return pick;
    }

    pick.cfg.encoder = find_onnx(root, "encoder");
    pick.cfg.decoder = find_onnx(root, "decoder");
    pick.cfg.joiner = find_onnx(root, "joiner");
    pick.cfg.tokens = find_file(root, {"tokens.txt"});
    if (pick.cfg.encoder.empty() || pick.cfg.decoder.empty() || pick.cfg.joiner.empty() ||
        pick.cfg.tokens.empty()) {
        pick.error = "KWS 目录缺少 encoder*/decoder*/joiner*.onnx 或 tokens.txt：" + dir;
        return pick;
    }

    if (!keywords_buf.empty()) {
        pick.cfg.keywords_buf = keywords_buf;
        return pick;
    }
    std::string file = keywords_file;
    if (file.empty()) file = find_file(root, {"keywords.txt"});
    if (file.empty()) {
        pick.error = "KWS 词表缺失：给定 --kws-keywords，或在目录内放 keywords.txt（" + dir + "）";
        return pick;
    }
    std::error_code file_ec;
    if (!fs::is_regular_file(file, file_ec)) {
        pick.error = "KWS 词表不存在：" + file;
        return pick;
    }
    pick.cfg.keywords_file = file;
    return pick;
}

}  // namespace doll::app
