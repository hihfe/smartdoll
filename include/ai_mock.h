#pragma once

// ===== ai_mock.h：06 AI 域的公开 mock 引擎契约 =====
// 测试、demo 与 mock e2e 共用；不依赖模型资产。
//   · make_asr：整句直接返回固定文字（可选延迟）。
//   · make_tts：按字符时长生成正弦波 PCM（模型原生格式由 native 指定）。
//   · make_scripted_llm：send_text 后自动按 chunks 回流 SSE 行（可选逐块延迟），
//     走 06 既有的断句/增量解析路径，不绕过 LLM 适配层。
// 真机装配仍走 make_sherpa_asr/make_sherpa_tts；本头只在 mock 场景引用。
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "ai.h"
#include "disp.h"

namespace ai::mock {

std::shared_ptr<AsrEngine> make_asr(std::string text, uint32_t delay_ms = 0);

std::shared_ptr<TtsEngine> make_tts(AudioFormat native = AudioFormat{16000, 1, 16, 0},
                                    double freq_hz = 440.0, uint32_t ms_per_char = 60);

// chunks = 增量文字片段；chunk_delay_ms > 0 时按块延迟回流（用于超时/节奏用例）。
std::shared_ptr<LlmTransport> make_scripted_llm(Dispatcher&, std::vector<std::string> chunks,
                                                uint32_t chunk_delay_ms = 0,
                                                std::string usage = R"({"total_tokens":0})");

}  // namespace ai::mock
