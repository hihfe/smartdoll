# 链路计时（DOLL_TRACE）

> 目标：跑 mock/真机对话链路时，能直接看到“采集 → ASR → LLM → TTS → 播放”各中间步骤的耗时，而不是只有一个总时长。

## 开关

```bash
DOLL_TRACE=1 ./build/tools/doll-hub \
  --in data/hello.wav --out out/reply-real.wav \
  --engine real --turns 1 --once --timeout 120 \
  --asr-dir "$ASR" --tts-dir "$TTS"
```

- 未设置 `DOLL_TRACE`（或设为 `0`）时零输出，行为与原来完全一致。
- 只写 stderr，不改协议、不改数据面、不影响测试断言。
- `tests/e2e/dialog_mock.sh` / `dialog_real.sh` 默认设置 `DOLL_TRACE=1`，并校验关键步骤确实出现。

## 行格式

```text
[trace] <monotonic_s> <组件> <步骤> +<相对耗时ms> <明细>
```

例：

```text
[trace] 88954.155s ai asr_ready +2178.4ms engine=real     # ASR 模型加载
[trace] 88956.555s ai tts_ready +4578.2ms engine=real     # TTS 模型加载（累计）
[trace] 88959.058s dlg speech_end +2371.7ms turn=0        # 一句话说了多久
[trace] 88959.112s dlg asr_final +54.6ms turn=0           # 句尾静音→ASR 终稿
[trace] 88959.115s dlg llm_first +2.6ms turn=0            # ASR 终稿→LLM 首增量
[trace] 88959.117s dlg tts_begin +2.0ms turn=0            # TTS 请求→开始合成
[trace] 88961.825s dlg tts_first_pcm +2707.8ms turn=0 ... # 开始合成→首块 PCM
[trace] 88961.825s dlg tts_done +0.4ms turn=0 asr_to_audio=2712.9ms speech_to_audio=2767.4ms
[trace] 88961.896s stio playback +5334.7ms bytes=60160 audio=1880.0ms
[trace] 88961.896s stio capture +5334.8ms bytes=72450 audio=2264.1ms
[trace] 88962.123s hub done +10152.9ms exit=0
```

时间戳来自 `CLOCK_MONOTONIC`（`steady_clock`），各进程共用同一时钟，可直接按时间戳合并多进程日志。

## 阶段含义

| 组件 | 步骤 | 含义 |
|---|---|---|
| `ai` | `asr_ready` | AI 进程启动后 ASR 模型加载完成 |
| `ai` | `tts_ready` | TTS 模型加载完成（相对 AI 启动累计） |
| `ai` | `engines_ready` | mock 引擎装配完成（真机用上面两条） |
| `ai` | `tts_drops` | TTS 写环丢块计数；正常为 0，非 0 说明背压重试后仍失败 |
| `dlg` | `speech_begin` | 收到 510，用户开始说话 |
| `dlg` | `speech_end` | 收到 511，一句结束；`+` 为这句话时长 |
| `dlg` | `asr_final` | 收到 512；`+` 为句尾→识别终稿（ASR 延迟） |
| `dlg` | `llm_first` | 首个 550；`+` 为 ASR 终稿→首 token（TTFT） |
| `dlg` | `tts_request` | 第一句送 TTS；`+` 为相对首 token |
| `dlg` | `tts_begin` | 收到 580；`+` 为 TTS 建单延迟 |
| `dlg` | `tts_first_pcm` | 第一块 TTS PCM 到 dialog；`+` 为合成首块延迟，含 `asr_to_pcm` |
| `dlg` | `llm_done` | 收到 551；`+` 为流式回复时长 |
| `dlg` | `turn_archived` | 本轮归档；`+` 为 ASR 终稿→归档 |
| `dlg` | `tts_done` | 本轮所有 TTS 完成；含 `asr_to_audio` / `speech_to_audio` |
| `stio` | `capture` / `playback` | 壳生命周期、字节数与对应音频时长 |
| `hub` | `done` | 整条链路总耗时与退出码 |

## 读数建议

- **首响延迟**看 `tts_first_pcm` 的 `asr_to_pcm`，或 `tts_done` 的 `speech_to_audio`。
- **ASR 慢不慢**看 `asr_final` 的 `+`；真机 paraformer-small 通常几十毫秒。
- **TTS 慢不慢**看 `tts_first_pcm` 的 `+`；VITS 非流式，首块时间≈整句合成时间。
- **模型加载**看 `asr_ready` / `tts_ready`；常驻运行时只发生一次。
- **TTS 截断**先看 `tts_drops`：非 0 表示写环背压重试后仍丢块，检查消费端（hub/dialog/05）是否停摆。
- **总时长**看 `hub done`；`e2e` 脚本还会额外打印 `e2e ... total`。

## 实现位置

| 位置 | 内容 |
|---|---|
| `include/trace.h` | `DOLL_TRACE` 开关、时间戳与格式化 |
| `tools/apps/ai_main.cc` | 模型加载计时 |
| `src/biz-dialog/dlg.cc` | 一轮内 ASR/LLM/TTS/归档计时 |
| `tools/audio/wav_pcm_shell.cc` | 05 采集/播放壳字节与音频时长 |
| `tools/apps/hub_main.cc` | 整链总耗时 |
| `tests/e2e/*.sh` | 打开计时、打印并校验关键步骤 |
