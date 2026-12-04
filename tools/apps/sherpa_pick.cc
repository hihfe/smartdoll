#include "sherpa_pick.h"

#include <algorithm>
#include <filesystem>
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

bool is_known_asr_type(const std::string& type) {
    return type == "paraformer" || type == "transducer" || type == "zipformer_ctc";
}

}  // namespace

AsrPick pick_asr(const std::string& dir, const std::string& model_type) {
    AsrPick pick;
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
    const fs::path root(dir);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        pick.error = "TTS 目录不存在：" + dir;
        return pick;
    }

    // 已知中文模型优先；int8 在同一模型族内优先（find_onnx 内排序）。
    std::string model = find_file(root, {"vits-zh-hf-fanchen-C.onnx"});
    if (model.empty()) model = find_onnx(root, "vits-aishell3");
    if (model.empty()) model = find_onnx(root, "vits-zh-hf-fanchen");
    if (model.empty()) model = find_onnx(root, "en_US-amy-low");
    if (model.empty()) model = find_onnx(root, "vits");
    if (model.empty()) model = find_onnx(root, "model");
    if (model.empty()) {
        pick.error = "TTS 目录缺少 .onnx 模型：" + dir;
        return pick;
    }

    pick.cfg.model = model;
    pick.cfg.tokens = find_file(root, {"tokens.txt"});
    if (pick.cfg.tokens.empty()) {
        pick.error = "TTS 目录缺少 tokens.txt：" + dir;
        return pick;
    }
    pick.cfg.lexicon = find_file(root, {"lexicon.txt"});
    if (fs::is_directory(root / "dict", ec)) pick.cfg.dict_dir = (root / "dict").string();
    if (fs::is_directory(root / "espeak-ng-data", ec))
        pick.cfg.data_dir = (root / "espeak-ng-data").string();
    return pick;
}

}  // namespace doll::app
