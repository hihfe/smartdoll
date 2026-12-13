#pragma once

// ===== ai_mock.h：06 AI 域的公开 mock 引擎契约 =====
// 测试、demo 与 mock e2e 共用；不依赖模型资产。
//   · make_asr：整句直接返回固定文字（可选延迟）。
//   · make_tts：按字符时长生成正弦波 PCM（模型原生格式由 native 指定）。
// LLM mock 已迁到 03（doll-net --mock）；本头只在 ASR/TTS mock 场景引用。
// 真机装配仍走 make_sherpa_asr/make_sherpa_tts。
#include <cstdint>
#include <memory>
#include <string>

#include "ai.h"

namespace ai::mock {

std::shared_ptr<AsrEngine> make_asr(std::string text, uint32_t delay_ms = 0);

std::shared_ptr<TtsEngine> make_tts(AudioFormat native = AudioFormat{16000, 1, 16, 0},
                                    double freq_hz = 440.0, uint32_t ms_per_char = 60);

// 假 KWS：累计 trigger_ms 音频后回一次命中；reset 后清零，可重复触发。
std::shared_ptr<KwsEngine> make_kws(std::string keyword = "小希",
                                    uint32_t trigger_ms = 800);

}  // namespace ai::mock
