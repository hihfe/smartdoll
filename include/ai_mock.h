#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "ai.h"

namespace ai::mock {

std::shared_ptr<AsrEngine> make_asr(std::string text, uint32_t delay_ms = 0);

std::shared_ptr<TtsEngine> make_tts(AudioFormat native = AudioFormat{16000, 1, 16, 0},
                                    double freq_hz = 440.0, uint32_t ms_per_char = 60);

std::shared_ptr<KwsEngine> make_kws(std::string keyword = "小希",
                                    uint32_t trigger_ms = 800);

}
