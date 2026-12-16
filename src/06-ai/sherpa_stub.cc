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

}
