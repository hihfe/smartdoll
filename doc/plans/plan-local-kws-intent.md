# 本地语音方案：唤醒/命令词 KWS + 意图拦截（语音纯本地 · 不上云）

> 状态：草案 v0.1 · 2026-12-11
> 依据：板上实测端侧通用 ASR/TTS 不达标（RTF 3.17、TTS 首块 66.8s，见
> [plan-asr-tts-lite.md](plan-asr-tts-lite.md) §0.2）；需求改为**语音完全不上云**、意图本地拦截。
> 云端方案（[plan-cloud-asr-tts.md](plan-cloud-asr-tts.md)）搁置备查。

---

## 0. 摘要

1. **语音链路全本地**：05 采集 → 06 前端常驻 KWS（唤醒词 + 命令词）→ 515/516 事件 →
   M2 规则意图 → 本地动作 + 预录提示音。音频不出设备。
2. **本期不做通用语音对话**：不启用整句 ASR、不启用 TTS、不调云端。现有 sherpa
   ASR/TTS 引擎保留为「可选慢档」（默认关闭），仅用于后续实验。
3. **KWS 复用现有依赖**：sherpa-onnx `KeywordSpotter`（与 sherpa ASR/TTS 同库同版本），
   模型 `kws-zipformer-wenetspeech-3.3M` int8 级；关键词表与阈值可配。
4. **回复走预录 PCM**：经现有 02 数据面投递（与 TTS 出块同路径），05 无需改动。
5. **预估**：约 3~4 人日（含板上误唤醒/CPU 实测）。

---

## 1. 决策

| # | 决策点 | 选择 | 依据 | 代价 | 影响面 |
|---|---|---|---|---|---|
| D1 | 语音是否上云 | **不上云，纯本地** | 隐私（儿童语音）；云端方案已搁置 | 放弃自由对话与云端算力 | 全局 |
| D2 | 本地识别范围 | **唤醒词 + 命令词**（有限词表） | 通用 ASR 在 A7 上不可用；有限词 KWS 轻量 | 只能理解词表内指令 | 06 前端 |
| D3 | 意图实现 | **规则优先**（关键词/正则/槽位），小模型二期 | 零模型成本、可解释、覆盖设备命令足够 | 泛化弱，需维护规则表 | M2 |
| D4 | 回复语音 | **预录固定 PCM**，不跑 TTS | 本地 TTS 首块 66.8s，不可接受；预录零延迟 | 回复固定、需维护音频资产 | M2 + 05 |
| D5 | 通用 ASR/TTS | **默认关闭**，代码保留（`local` 慢档） | 不删除既有能力；便于后续对比/实验 | 代码与测试需保留 | 06 装配 |
| D6 | KWS 落点 | 06 语音前端、VAD 之前，**常驻** | 与 VAD/切句同层；唤醒前不上传 | 常驻逐帧推理占 CPU | 06 |
| D7 | 会话策略 | 唤醒命中后开**命令窗口**（仅命令词），静音超时（默认 8s）或命中后关闭 | 避免误把普通对话当命令 | 窗口内仍只听命令词 | 06 + M2 |
| D8 | 词表/阈值 | `keywords.txt` + `DOLL_KWS_THRESHOLD` 可配 | 误唤醒与命中率需现场调 | 调参工作 | 装配 |

---

## 2. 架构与数据流

### 2.1 依赖图

```text
05 采集 ──（始终转发）──► 06 前端
                            │
                            ├─ KWS（常驻，本地）：唤醒词 / 命令词
                            │      ├─ 命令词命中 ──516──► M2 规则意图 ──► 本地业务 + 预录提示音
                            │      └─ 唤醒词命中 ──515──► M2 开命令窗口（仅命令词）
                            ├─ VAD / 切句（现有；本方案不产整句上云）
                            └─ 音频仅在「慢档」启用时才进 ASR（默认关）

M2：唤醒前也把麦克风块转给 06（否则 KWS 听不到）；会话外不做整句累计
05：播放预录 PCM 与现有 TTS 出块同一路径（02 数据面），不改

分层：05 设备 IO → 06 AI 引擎（KWS）→ M2 业务策略；依赖单向，无云端依赖
```

### 2.2 关键流程

```text
常驻：麦克风块 → 06 KWS 逐帧 → 无命中则丢弃（不累计、不上传）
命中命令词：516 → M2 意图表 → 本地动作（如停止/睡觉/音量）→ 投递预录 PCM 到 05
命中唤醒词：515 → M2 打开命令窗口（默认 8s，静音或超时关闭）
窗口内再命中命令词：516 → 同上
窗口超时：回常驻监听（无任何网络行为）
```

### 2.3 性能目标（以板上实测为准）

| 项 | 目标 | 测量方式 |
|---|---|---|
| KWS 逐帧 RTF | < 0.2 | `kws_bench`（新增，喂 WAV 计帧耗时） |
| 命令响应（句尾→动作） | < 300ms | 板上 e2e + `DOLL_TRACE` |
| 预录提示音起播 | < 50ms | 05 播放计时 |
| 安静房间误唤醒 | < 1 次/小时 | 连续 1 小时录音回放 |
| 常驻 CPU | 单核 < 30% | `top`/`pidstat` 采样 |
| `doll-ai` RSS | 不高于现有 179MB | `VmHWM` |

---

## 3. 契约增量（只增不改）

```cpp
// 06 号段 510–549 语音前端：515/516 为本方案新增
inline constexpr EventDef kTypeSpeechWake    {515, kAi, Qos::kBlock};  // 唤醒词命中
inline constexpr EventDef kTypeSpeechCommand {516, kAi, Qos::kBlock};  // 命令词命中

struct WakeHit {              // 515/516 负载
    uint32_t    word_id;      // 词条编号（keywords.txt 顺序）
    std::string text;         // 词条文本（UTF-8）
    uint64_t    t_ns;         // 命中时刻（CLOCK_MONOTONIC）
};

struct KwsConfig {            // 06 装配参数
    std::string model_dir;    // encoder/decoder/joiner + tokens.txt
    std::string keywords_file;// 关键词表（含 boosting 字段）
    float       threshold = 0.25f;
    uint32_t    session_ms = 8000;   // 唤醒后命令窗口
};

// 工厂（与 sherpa ASR/TTS 同风格；未编译/装载失败返回 kEngine）
std::expected<std::shared_ptr<KwsEngine>, int32_t> make_kws(const KwsConfig&);
```

`KwsEngine` 是新增的引擎类别（常驻听、门控语义），不是 `AsrEngine` 的实现；
只在 06 前端线程调用，逐帧 `feed()` 返回命中词条。

---

## 4. 任务表

### P0 模型与骨架

| ID | 任务 | 文件 | 验收 |
|---|---|---|---|
| T0.1 | KWS 模型获取 | `tools/fetch_sherpa.sh`（`--kws-model`） | 取 `kws-zipformer-wenetspeech-3.3M` int8；落独立目录，旧模型不动 |
| T0.2 | 关键词表 | `data/kws/keywords.txt`（新增） | 唤醒词 + 命令词；含 boosting；格式与 sherpa 一致 |
| T0.3 | KWS 基准工具 | `tools/apps/kws_bench.cc`（新增） | 喂 WAV 输出逐帧耗时/RTF/命中序列 |
| T0.4 | 契约增量 | `include/ai.h` | 515/516、`WakeHit`、`KwsConfig`、`make_kws` 编译通过 |

### P1 本地链路（核心）

| ID | 任务 | 文件 | 验收 |
|---|---|---|---|
| T1.1 | KWS 引擎薄壳 | `src/06-ai/kws.cc` | sherpa-onnx KeywordSpotter RAII；feed 返回命中 |
| T1.2 | 06 前端接入 | `src/06-ai/ai.cc` | 常驻 KWS；命中投 515/516；不阻塞事件循环 |
| T1.3 | M2 音频常转 | `src/biz-dialog/dlg.cc` | 唤醒前也转麦克风块给 06；会话外不累计整句 |
| T1.4 | 规则意图表 | `src/biz-dialog/intent.cc`（或 `dlg.cc`） | 词条 → 意图 → 动作；新增意图只加行 |
| T1.5 | 预录提示音 | M2 + `data/prompts/` | 命中后经 02 数据面投 PCM；05 不改 |
| T1.6 | 装配与开关 | `tools/apps/ai_main.cc`、`ai_options.*` | `--kws-dir/--kws-keywords/--kws-threshold`；默认关=不启用 |

### P2 测试

| ID | 任务 | 文件 | 验收 |
|---|---|---|---|
| T2.1 | 假 KWS / 夹具 | `tests/common/`、`tests/mech/` | 唤醒/命令/噪声 WAV；假引擎注入命中，验证 515/516 与窗口状态机 |
| T2.2 | 意图单测 | `tests/unit/` | 规则表覆盖：命中/未命中/歧义 |
| T2.3 | 回归 | `tests/` | 既有 424 项不回归；慢档默认关不影响既有用例 |

### P3 板上实测与调参

| ID | 任务 | 验收 |
|---|---|---|
| T3.1 | KWS RTF / CPU | 1 小时连续跑，RTF < 0.2、CPU < 30% |
| T3.2 | 误唤醒 / 命中率 | 安静房间 < 1 次/小时；唤醒/命令命中率记录 |
| T3.3 | 端到端时延 | 句尾→动作 < 300ms；提示音起播 < 50ms |
| T3.4 | 儿童语音 | 至少 2 名儿童测试，记录命中率与阈值建议 |

### P4 文档

| ID | 任务 | 文件 |
|---|---|---|
| T4.1 | 模块文档补 KWS 与意图 | `doc/modules/06-ai.md`、`doc/modules/biz-dialog.md` |
| T4.2 | 选型表补 KWS | `doc/tech-stack.md` |
| T4.3 | 运行/词表/预录说明 | `README.md`、`data/kws/README.md` |
| T4.4 | 本文件状态与实测回填 | 本文件 |

---

## 5. 文件改动清单

| 文件 | 类型 | 说明 |
|---|---|---|
| `include/ai.h` | 改（只增） | 515/516、WakeHit、KwsConfig、make_kws |
| `src/06-ai/kws.cc` | 新增 | KeywordSpotter 薄壳 |
| `src/06-ai/ai.cc` | 改 | 前端常驻 KWS + 事件投递 |
| `src/biz-dialog/dlg.cc` / `intent.cc` | 改/新增 | 音频常转、规则意图、提示音投递 |
| `tools/apps/kws_bench.cc` | 新增 | KWS 基准 |
| `tools/fetch_sherpa.sh` | 改 | `--kws-model` |
| `data/kws/keywords.txt`、`data/prompts/*.pcm` | 新增 | 词表与预录提示音 |
| `tests/unit/*`、`tests/mech/*` | 新增 | 规则、窗口状态机、假引擎 |
| `doc/...`、`README.md` | 改 | 见 P4 |

---

## 6. 风险与回退

| 风险 | 触发信号 | 回退/处置 |
|---|---|---|
| 误唤醒 | 安静房间 > 1 次/小时 | 调 boosting/阈值；加二次确认；必要时换更小/更专模型 |
| 儿童发音命中率低 | 儿童测试命中率低 | 词表加叠词/近音变体；重训或换模型 |
| 常驻 CPU 抢占音频 | 采集/播放卡顿 | 降帧率/降采样；KWS 独立线程；实测 RTF 不过则换模型 |
| 词表覆盖不足 | 用户常说词表外的指令 | 意图表与词表迭代；必要时再评估「慢档 ASR」 |
| 无自由对话（产品） | 用户期望聊天 | 明确产品边界；可后续用 App/文字入口；语音仍不上云 |
| 预录音资产维护 | 文案变更 | 提示音与意图表同仓管理，脚本生成/校验时长与格式 |

---

## 7. 里程碑

| 里程碑 | 内容 | 出口条件 |
|---|---|---|
| M0 | P0 完成 | 模型/词表/基准/契约就绪 |
| M1 | P1 完成 | 唤醒与命令词本地闭环（动作 + 提示音） |
| M2 | P2 完成 | 单测/回归绿；窗口状态机可测 |
| M3 | P3 完成 | 板上 RTF/CPU/误唤醒/时延达标 |
| M4 | P4 完成 | 文档与词表/提示音一致，可交付 |

---

## 8. 未决（需产品确认）

1. **词表**：唤醒词（如「小希」）与命令词（「停下」「睡觉」「静音」「音量加/减」…）的最终列表。
2. **预录文案**：每个意图对应的提示音文本、音色与时长。
3. **是否需要唤醒词**：命令词常开也能工作；唤醒词的价值是减少误触发与明确交互起点。
4. **自由对话的替代入口**：App/屏幕文字？还是本期完全不做。
5. **KWS 模型档位**：`wenetspeech-3.3M` 与更小模型的命中率/CPU 取舍，需板上实测。
