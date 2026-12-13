// 06 AI 域：sherpa-onnx 未启用时的装配桩。
// 保持工厂签名稳定：装配处无需 #ifdef；返回 kEngine = 分件置死（AiDeps 不注入）。
#include "ai.h"

namespace ai {

std::expected<std::shared_ptr<AsrEngine>, int32_t> make_sherpa_asr(const SherpaAsrConfig&) {
    return std::unexpected(int32_t(AiErr::kEngine));
}

std::expected<std::shared_ptr<TtsEngine>, int32_t> make_sherpa_tts(const SherpaTtsConfig&) {
    return std::unexpected(int32_t(AiErr::kEngine));
}

std::expected<std::shared_ptr<KwsEngine>, int32_t> make_sherpa_kws(const SherpaKwsConfig&) {
    return std::unexpected(int32_t(AiErr::kEngine));
}

}  // namespace ai
