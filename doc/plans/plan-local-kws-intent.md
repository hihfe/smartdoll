# 唤醒词方案（一期：仅唤醒，复用现有 ASR/TTS/LLM）

> 状态：已落地 · 2026-12-12
> 背景：新板端侧 ASR/TTS 实测达标（ASR RTF 0.174、TTS 首块 0.97s、说完→首播 1.64s），
> 不再用有限词表替代通用对话；唤醒词只做「空闲 → 开会话」的入口。
> 原「KWS + 命令词 + 规则意图 + 预录回复」方案收窄：命令词/意图/预录回复移出本期。

---

## 0. 范围

1. **只做唤醒**：05 采集 → 06 常驻 KWS → 515 `kTypeWakeHit` → M2 空闲时 `begin()`。
2. **唤醒后走现有链路**：`asr_open` → ASR → LLM → TTS → 05 播放，不改四步流水线。
3. **不新增进程**：KWS 住 06 AI 进程；hub/05 数据面零改动。
4. **开关即严格**：显式开启唤醒（`--wake` / `DOLL_WAKE=1`）时模型/引擎必须就位，失败直接退出；
   未开启时行为与旧版完全一致（CI/mock 不依赖模型）。

## 1. 决策

| # | 决策点 | 选择 | 依据 | 代价 |
|---|---|---|---|---|
| D1 | 唤醒后 ASR 生命周期 | **唤醒时才 `asr_open`** | 空闲只跑 KWS；ASR 模型启动已加载，建流毫秒级；06 保持无状态 | 唤醒瞬间有几拍音频在建流前丢弃 |
| D2 | 唤醒检测 | **sherpa KeywordSpotter**（3.3M int8） | v1.12.14 C API 已带；常驻开销低、词表可配 | 需模型与词表 |
| D3 | 不可用退化 | **启动失败直接退出**（仅唤醒开启时） | 配置错误早暴露 | 无模型环境不能开唤醒；运行中引擎故障退化为关唤醒 |
| D4 | 唤醒流键 | `wake_src` 与 `asr_src` 分离 | 06 同一个 `src` 不能同时挂 KWS 与 ASR | 配置需多一个流键 |

## 2. 数据流

```text
启动：doll-ai --wake → 装配 KWS（失败 exit 1）
      dialog → ai::kws_open(wake_src, keywords, threshold, cooldown) → 502
      05 采集常开（dialog notify start）

空闲：05 → hub → dialog → 块头 peer=wake_src → 06 KWS → 未命中丢弃

唤醒：06 命中 → 515(WakeHit) → dialog 无会话 → begin(local route)
      → asr_open(asr_src) → kListening → 麦克风切到 ASR 路径

会话：05 → hub → dialog → peer=asr_src → 06 ASR/VAD → LLM → TTS（现有链路）

结束：空闲超时 1010 → end_session(cancel ASR) → 回空闲 → 麦克风重新转 wake_src
```

- 唤醒词本身不进 ASR；一期不做 pre-roll。若现场出现「唤醒词+命令连说」被切头，再在 06 加 300–500ms 回放。
- 会话存在时收到 515 一律忽略；打断仍由 510 barge-in 负责。

## 3. 契约增量（只增不改）

```cpp
inline constexpr EventDef kTypeWakeHit {515, kAi, Qos::kBlock};   // 负载 = WakeHit

struct KwsSpec {
    uint32_t    src;            // wake_src，必须区别于 asr_src
    AudioFormat fmt;
    std::string keywords;       // 词表文件路径
    std::string keywords_buf;   // 内联词表（优先）
    float       threshold;      // 默认 0.25
    float       score;          // 默认 1.0
    uint32_t    cooldown_ms;    // 默认 1500
};
struct WakeHit { std::string keyword; float score; uint64_t t_ns; };

class KwsEngine {
    virtual std::expected<std::optional<KwsHit>, int32_t>
        accept(std::span<const std::byte> pcm, const AudioFormat& fmt) = 0;
    virtual void reset() = 0;
};

TaskId kws_open(Ai&, const KwsSpec&, PipeId events);   // 502 为建流回执
std::expected<std::shared_ptr<KwsEngine>, int32_t> make_sherpa_kws(const SherpaKwsConfig&);
```

- 06 内 `wakes` 映射与 `streams` 分离；单唤醒流约束（第二路回 `kRejected`）。
- RPC：`{"op":"kws_open","src","fmt","keywords","keywords_buf","threshold","score","cooldown_ms","events","hint"}`。

## 4. 装配与配置

| 位置 | 增量 |
|---|---|
| `doll-ai` | `--wake` / `--wake-mock` / `--kws-dir` / `--kws-keywords` / `--kws-threshold` / `--kws-score`；`DOLL_WAKE`、`DOLL_KWS_DIR`、`DOLL_KWS_KEYWORDS` |
| `doll-dialog` | `DialogSpec.wake_*`、`start_wake`、空闲转发、515→begin、`wake_ready` |
| `doll-hub` | 透传上述参数；`--wake-src` 默认 1001 |
| `fetch_sherpa.sh` | `--kws-model wenetspeech`（落 `vendor/sherpa/models/`） |
| `doll-kws-bench` | 逐拍 RTF / 命中序列 / RSS |
| `data/kws/` | 词表示例 + 格式说明 |

## 5. 验收

| 层 | 验收点 |
|---|---|
| unit | 词表/阈值/冷却解析；`pick_kws` 目录识别；RPC 往返 |
| mech | 静音不出 515；命中一次；冷却抑制；wakes/streams 不串流；空闲 515→开会话；会话内 515 被忽略 |
| 启动 | `--wake` + 模型缺失 → `doll-ai` 非零退出；不带 `--wake` 正常起 |
| e2e | `e2e_dialog_wake_mock`（uring + epoll）：trace 先 `wake_hit` 后 `speech_begin`，输出 WAV 非静音 |
| 板端 | KWS RTF < 0.2；空闲单核 < 30%；唤醒→515 < 300ms；误唤醒 < 1 次/小时 |

## 6. 风险

- 唤醒词与命令连说时开头可能被切：先测，必要时加 pre-roll。
- 阈值/boosting/词表 token 需按模型现场调；词表 token 必须与 `tokens.txt` 一致。
- 运行中 KWS 故障当前只关唤醒、不杀 06（hub 尚无子进程重启）；若要严格退出，需先补 hub 监护。
