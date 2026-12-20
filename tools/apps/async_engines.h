#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>

#include "ai.h"

namespace doll::app {

using AsrLoader = std::function<std::expected<std::shared_ptr<AsrEngine>, int32_t>()>;
using TtsLoader = std::function<std::expected<std::shared_ptr<TtsEngine>, int32_t>()>;

std::shared_ptr<AsrEngine> start_async_asr(AsrLoader loader);
std::shared_ptr<TtsEngine> start_async_tts(TtsLoader loader);

}
