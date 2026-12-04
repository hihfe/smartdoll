# T3 对话链路落地计划（WAV · 真 ASR/TTS · 星型多进程）

> 状态：草案 v0.1 · 2026-11-30
> 基线：`ctest --test-dir build` 213/213 通过
> 范围：从当前基线到「四进程星型 + WAV 进/出 + 真 ASR/TTS + 进程内 mock LLM」跑通一轮及多轮对话
> 非范围：03 真网络、真 LLM 服务、ALSA 真机麦克风/扬声器、事务 IO、仿生、进程崩溃重启、SCM_RIGHTS 重连

---

## 0. 摘要

目标链路：

```
05(WAV 采集) → hub → dialog → hub → 06(ASR) → 06(mock LLM) → 06(TTS) → hub → dialog → hub → 05(WAV 播放)
```

先读结论：

1. **06 的三段状态机、02 RPC 服务端、05 流式侧、213 条测试都已就绪**，缺的是装配、换封、dialog、hub 和真机模型。
2. **关键发现：02 数据面跨进程尚未落地。** 当前 `src/02-ipc/ipc.cc` 的 `ShmRing` 只在**单进程内环回**，`ring_for()` 为本进程创建 memfd，没有把 fd 交给对端；`doc/modules/02-ipc.md:436` 明确写着「fd 走 `SCM_RIGHTS` 或 fork 继承（待落地）」。因此四进程 T3 的音频数据过不去，**必须先补 P1**。
3. 估算（单人顺序）：**约 29–44 人日 ≈ 6–9 周**；两人并行约 **4–6 周**。第一版 mock 链路（P0–P5）单人约 **5–8 周**，两人并行约 **3.5–5.5 周**。
4. 最大不确定性不在 06，而在 **02 跨进程数据面**、**hub 转发**、**中文 TTS 模型**三处。

---

## 1. 目标与验收（DoD）

### 1.1 功能目标

- 四个进程：`hub`（中枢/转发）、`05`（流式设备，WAV 壳）、`06`（AI，真 ASR/TTS + 脚本 LLM）、`dialog`（biz-dialog）。
- 输入一个 16 kHz / 单声道 / 16 bit PCM WAV，输出一个 TTS 回复 WAV。
- 支持至少两轮对话；说话期支持 barge-in（打断 LLM/TTS，回到倾听）。
- 一条命令跑完；退出码 0；socket 与 WAV 收尾干净。

### 1.2 验收命令（目标形态）

```bash
# mock 链路：不依赖模型，CI 常绿
./build/tools/doll-hub \
  --in  data/hello.wav \
  --out out/reply.wav \
  --engine mock \
  --turns 2 \
  --once

# 真机链路：模型存在才跑，否则 CTest SKIP
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-zh-... \
./build/tools/doll-hub \
  --in  data/hello.wav \
  --out out/reply.wav \
  --engine real \
  --once
```

> 目标名以 CMake 最终落地为准；`tools/` 下的可执行先按 `doll-*` 命名。

### 1.3 通过标准

| 项 | 标准 |
|---|---|
| 事件链 | dialog 日志出现 `512 → 550* → 551 → 580 → 103* → 581`（见附录 B） |
| ASR | 真机：`AsrResult.text` 非空；mock：固定文本 |
| TTS | 输出 WAV 时长 > 1 s、RMS 高于静音阈值；真机可回灌 ASR 校验关键词 |
| 多轮 | 两轮 `Turn` 归档，`heard/reply` 正确，历史按 `max_history` 裁剪 |
| 打断 | 说话态收到 `SpeechBegin` → `cancel(llm/tts)` → 本轮 `kInterrupted` → 新轮 |
| 生命周期 | 子进程全部回收；socket 清理；WAV 头有效；无僵尸进程 |
| 测试 | `e2e_dialog_mock` 常绿；`e2e_dialog_real` 有模型则跑、无模型 SKIP |

---

## 2. 已定决策

| # | 决策 | 选择 | 影响 |
|---|---|---|---|
| D1 | 目标形态 | T3 多进程星型，hub 从第一天就在 | 无「直连过渡」；P5 前置到首跑 |
| D2 | 音频出入口 | WAV 文件 | 不依赖声卡；05 用 `PcmShell` 注入 WAV 壳 |
| D3 | ASR/TTS | 真机 sherpa-onnx | 需要模型资产；中文 TTS 需另选 VITS |
| D4 | mock LLM | 进程内 `LlmTransport` | 不引入 03；06 内脚本回包，仍走 SSE 解析 |
| D5 | mock 代码 | 公开 `ai_mock` 契约 | `include/ai_mock.h` + `src/06-ai/mock_engines.cc` |
| D6 | 中文 TTS | 中文 VITS | P0 验证 `vits-zh-hf-fanchen-C` / `vits-zh-aishell3`，英文 amy 作回退 |
| D7 | dialog 范围 | 含 barge-in + 多轮 | P4 约 8–12 人日；需历史与状态机测试 |
| D8 | 进程监护 | 只拉起 + 等待 | 不做崩溃重启；环 fd 可用 fork 继承，不急着上 SCM_RIGHTS |

### 2.1 待评审的技术默认

| # | 决策 | 默认方案 | 备选 | 理由 |
|---|---|---|---|---|
| T1 | 02 跨进程数据面 | **fork 继承环 fd** | SCM_RIGHTS | 与 D8 匹配；hub 拉起子进程前建环，env 传 fd；重启/重连再上 SCM_RIGHTS |
| T2 | hub 数据路由 | 数据块前加 2 字节 `[src][dst]` 角色头 | 每方向独立连接 | 每子进程只连 hub 一次；hub 只按角色路由，不解释 PCM |
| T3 | RPC 客户端 | 同步桩（独立控制 pipe，线程池 ≥2） | 异步命令 + 完成事件 | 保持门面签名；控制调用低频；后续可迁移 |
| T4 | 中文 VITS 选型 | P0 先试 `vits-zh-hf-fanchen-C` | `vits-zh-aishell3` / 英文 amy | 单说话人、配置简单；失败再换 |

---

## 3. 现状与差距

### 3.1 已落地（有测试证据）

- **01 分发 / 02 IPC / 04 定时**：事件循环、管道、UDS 控制面、请求表、超时、数据面环（单进程）。
- **05 流式侧**：ALSA 采集/播放线程、`PcmShell` 注入、xrun 自愈、`take_data` 拉取。
- **06 AI**：ASR 前端（归一化、VAD/信上游切句、seq 对账）、任务账本、LLM SSE 解析、TTS 归一化/重切块、02 RPC 服务端、数据面出入块。
- **sherpa-onnx 壳**：ASR/TTS 适配层已写；库在 `vendor/sherpa/lib`，模型未入库。
- **测试**：213 条全绿（含 06 全套机制、02 RPC、05 流式、sherpa SKIP 用例）。

### 3.2 缺口

| # | 缺口 | 证据 | 影响 | 归属 |
|---|---|---|---|---|
| G1 | 02 数据面跨进程未落地 | `src/02-ipc/ipc.cc:660` `ring_for` 只建本进程环；`doc/modules/02-ipc.md:436` 标「待落地」 | 四进程音频过不去 | **P1** |
| G2 | 无装配入口/可执行 | `CMakeLists.txt` 只有静态库；`add_executable` 仅测试 | 无法跑完整链路 | P5 |
| G3 | 06 客户端半边缺失 | `include/ai.h:232`「当前直接驱动进程内本体，02 RPC 桩后补」 | dialog 不能跨进程调 06 | P2 |
| G4 | mock 引擎只在 tests | `tests/mech/test_ai_mech.cc:65/95/133` | demo/CI 不能复用 | P2 |
| G5 | mock LLM 不自动回包 | tests 手工 `push`；回包事件 506 在 `ai_internal.h` | 无法独立跑通 LLM 段 | P2 |
| G6 | LLM 首增量超时竞态 | `ai.cc:1084` 先 `send_text`，`1093` 才挂 timer；快速回包会留下未撤销 timer | 长回复可能被误杀 | P2 |
| G7 | 05 写裸 PCM，06 认 `VoiceBlockHeader` | `stio.cc:169` 写裸 PCM；`ai.cc` 入流按头解析 | 需 M2/中间层换封 | P4 |
| G8 | biz-dialog 仅文档 | 无 `include/dlg.h`、无 `src/biz-dialog/` | 四步编排/拼句/历史/打断全缺 | P4 |
| G9 | 无 hub/进程宿主 | 无 `tools/apps/` | 无法拉起/转发 | P5 |
| G10 | 中文 TTS 模型缺失 | `vendor/sherpa/README.md` 只有英文 amy | 中文回复出声需另配 | P0/P6 |
| G11 | 文档漂移 | `doc/Architecture.md:124-127` 把 03/biz-dialog 标 ✅ | 排期误判 | 收尾 |

---

## 4. 目标架构

### 4.1 进程与连接

```mermaid
flowchart LR
    HUB["hub<br/>02 星型转发 · 拉起/等待"]
    SIO["05 stio<br/>WAV 采集/播放"]
    AI["06 ai<br/>真 ASR/TTS + 脚本 LLM"]
    DLG["dialog<br/>biz-dialog"]

    SIO <-->|"控制面 + 数据面环"| HUB
    AI  <-->|"控制面 + 数据面环"| HUB
    DLG <-->|"控制面 + 数据面环"| HUB
```

- 每个子进程只连 hub 一次；hub 不做业务、不解释 PCM。
- 控制面：`request/respond`（dialog→06 门面调用）、`notify`（06 任务事件 / 05 start-stop / 设备事件）。
- 数据面：每子进程与 hub 之间一对 SPSC 环（in/out），fork 继承 fd。

### 4.2 数据面：fork 继承环 + 角色头

**为什么不用现有 `ring_for`**：它是单进程环回语义，创建方既是写者又是读者；跨进程需要把 memfd 与 eventfd 共享给对端，且写侧不应对自己的 tx 环挂读单。

**v1 方案**：

1. hub 在 `fork/exec` 子进程之前，为每个子进程创建两条环：
   - `hub→child`：hub 写，child 读；
   - `child→hub`：child 写，hub 读。
2. hub 通过环境变量把 4 个 fd 传给子进程：`DOLL_RING_TX_MEMFD/EFD`、`DOLL_RING_RX_MEMFD/EFD`。
3. 子进程 `ipc::connect` 后调用 `ipc::adopt_data_rings(ipc, hub_peer, tx_fd, tx_efd, rx_fd, rx_efd)`：
   - 只对 `rx` 环挂 eventfd 读单；
   - `tx_ring[hub] = tx`，`rx_ring[hub] = rx`。
4. hub 侧同样为每个 child peer 注册 tx/rx 环，只对自己的 `rx` 环挂读单。

**hub 数据路由头**（2 字节，hub 层约定，02 不解释）：

```
[ u8 src_role ][ u8 dst_role ][ payload... ]
  1=hub 2=05 3=06 4=dialog
```

- 05 采集：`[05][dialog] + 裸 PCM`
- 06 TTS：`[06][dialog] + VoiceBlockHeader + PCM`
- dialog 上行：`[dialog][06] + VoiceBlockHeader + PCM`
- dialog 下行：`[dialog][05] + 裸 PCM`
- hub 只读 2 字节决定去向，转发后由目标剥头；不解析 `VoiceBlockHeader`/PCM。
- 非法角色/无目标：丢弃并计数，不阻塞 hub。

**环容量**：`kRingBytes = 1 MiB`（`src/02-ipc/ipc_internal.h`）。TTS 出块建议 `period_frames = 8000`（0.5 s/块，16 KB @16k/mono/16bit）；环满由 06 按背压重试，`tts_write_drops` 应恒为 0。

### 4.3 控制面

| 消息 | 方向 | 路由依据 | hub 动作 |
|---|---|---|---|
| `kTypeIpcRequest` | dialog → hub → 06 | 连接角色 `dialog`，请求体 `op` 属 AI 四操作 | 建 `Pending{origin, hub_req}` → 转发 → 响应回 origin |
| `kTypeIpcResponse` | 06 → hub → dialog | `Pending` 表 | `ipc::respond` 回原请求 |
| `kTypeIpcNotify` | 06/05 → hub → dialog | `src` 角色 | 原样转发 |
| `kTypeIpcNotify` | dialog → hub → 05 | 通知体 `"dst":"stio"` | 原样转发 |
| `kTypeIpcDataReady` | 任意 → hub → 目标 | 数据头 `src/dst` | 读 view → 写目标环 → `release` |
| `kTypeIpcBroken` | 子进程断 | 连接 | 标记死亡；未决请求回 `kBroken`；v1 不重启 |

**角色握手**：子进程 `connect` 后先发一条 notify：

```json
{"hello":"dialog","token":"dlg-1"}
```

hub 收到后绑定 `PeerId ↔ role`，再放行数据/请求。hub 只在所有角色到齐后启动 dialog（或让 dialog 等待 ready notify）。

### 4.4 一轮事件流

```mermaid
sequenceDiagram
    participant S as 05(WAV)
    participant H as hub
    participant D as dialog
    participant A as 06(AI)

    S->>H: [05][dialog] 裸 PCM
    H->>D: 数据块
    D->>D: 换封 VoiceBlockHeader(peer=7, seq++)
    D->>H: [dialog][06] VoiceBlockHeader+PCM
    H->>A: 数据块
    A->>H: 510/511/512 notify
    H->>D: notify
    D->>H: llm_request（request）
    H->>A: request
    A->>H: 550* / 551 notify
    H->>D: notify
    D->>H: synthesize（request）
    H->>A: request
    A->>H: 580 + [06][dialog] PCM 块
    H->>D: 数据块
    D->>H: [dialog][05] 裸 PCM
    H->>S: 数据块
    A->>H: 581 notify
    H->>D: notify
```

打断：dialog 在 `kThinking/kSpeaking` 收到 510 → `cancel(llm)` / `cancel(tts)` → `Turn(kInterrupted)` → 回 `kListening`；05 继续采集，下一句照常。

---

## 5. 工作分解

| # | 阶段 | 工作包 | 产出/验收 | 依赖 | 人日 |
|---|---|---|---|---|---|
| **P0** | 前置资产 | ASR `paraformer-zh-small`；中文 VITS 选型/下载；sherpa 加载 smoke；WAV 规格 | 手工 `wav→text`、`text→wav` 各一条 | 网络/磁盘 | 0.5–1 |
| **P1** | 02 跨进程数据面 | `ShmRing` adopt 构造 + `memfd_fd()`；`rx_ring` 表；`adopt_data_rings`；`take_data`/`on_wake` 优先 rx；fork 双进程测试 | 两进程双向写读、唤醒、seq、丢块、关闭全绿；既有 213 不回归 | — | 5–8 |
| **P2** | 06 补齐 | `ai_mock.h` + `mock_engines.cc`；client 模式 + RPC 编码/等待；`on_client_event`；修首增量竞态；单 LLM 在飞 | 单测/机制测；06 可被独立进程 RPC 调用 | P0（模型可并行） | 3–4 |
| **P3** | 05 WAV | `WavPcmShell` 采集/播放；`stio_main.cc`；`start/stop` 控制；WAV 收尾 | 读写测试；05 进程起停干净 | — | 1.5–2 |
| **P4** | dialog 完整 | `dlg.h` + `dlg.cc`：状态机、换封、拼句、TTS、barge-in、多轮历史、1010/1011、兜底话、Turn 归档 | 纯函数/机制测；进程内 06 两轮 + 打断 | P2 | 8–12 |
| **P5** | 星型四进程 | hub 转发（request/notify/data + 角色头 + 环 fd 继承）；`ai/stio/dialog/hub` 四个 main；拉起/等待/收尾 | hub 双假 peer 单测；四进程 mock e2e；kill 子进程明确报错 | P1,P3,P4 | 8–12 |
| **P6** | 真机联调 | 换 sherpa 真 ASR/TTS；中文 TTS 音质/时延；环满/丢块；失败路径；README/CI | 真模型 e2e：ASR 文本非空、out.wav 时长/RMS 达标 | P5 | 3–5 |

### 5.1 P1：02 跨进程数据面（新增前置）

**改动文件**

- `src/02-ipc/ipc_internal.h` / `ipc.cc`
  - `ShmRing(int memfd, int efd, size_t map_size)`：adopt 已存在的 fd，`mmap` 后不 close 对端 fd（本进程持有的 fd 由 RAII 关闭）。
  - `int memfd_fd() const`：给 hub 取 fd 传给子进程。
  - `RingRecord` 增加方向；`Ipc` 增加 `std::unordered_map<PeerId, RingId> rx_ring`。
  - `take_data`：优先 `rx_ring[to]`，回退 `tx_ring[to]`（保留单进程环回测试语义）。
  - `on_wake`：优先 `rx_ring[ev.source]`，回退 `tx_ring[ev.source]`。
  - `close_peer`：同时清 `rx_ring`。
- `include/ipc.h`
  - `bool adopt_data_rings(Ipc&, PeerId, int tx_memfd, int tx_efd, int rx_memfd, int rx_efd);`
  - 说明：只对 rx 环挂唤醒读单；tx 环不挂读单（跨进程后写者不是读者）。
- `tests/mech/test_ipc_xproc.cc`
  - `fork()` 子进程 adopt 父进程建的环；父写子读、子写父读；验证 `DataReady`、`take_data`、seq、`kTypeIpcDataLost`、关闭。

**关键不变量**

- 每条环只有一个读者；eventfd 只由读者挂读单。
- 写侧 `write_data` 只碰 `tx_ring`；读侧 `take_data`/`on_wake` 只碰 `rx_ring`。
- 环满 `write_data` 返回 false，调用方丢弃并计数；hub 转发同样处理。
- 单进程环回路径保留，供既有 02/05/06 测试使用。

### 5.2 P2：06 补齐

**`include/ai_mock.h`（新）**

```cpp
namespace ai::mock {
std::shared_ptr<AsrEngine> make_asr(std::string text, uint32_t delay_ms = 0);
std::shared_ptr<TtsEngine> make_tts(AudioFormat native = {16000, 1, 16, 0},
                                    double freq_hz = 440.0, uint32_t ms_per_char = 60);
std::shared_ptr<LlmTransport> make_scripted_llm(
    Dispatcher&, std::vector<std::string> chunks,
    uint32_t chunk_delay_ms = 0, std::string usage = R"({"total_tokens":0})");
}
```

**`src/06-ai/mock_engines.cc`（新）**

- `ScriptedLlm::open(pipe)` 记事件管道；`send_text(conn, body)` 解析 messages，按 `chunks` 逐条 `disp::post` 内部事件 `kTypeAiLlmText`（SSE 行），最后 `[DONE]`；可选延迟。
- mock ASR/TTS 只给测试与 mock e2e 用；P6 换真机。

**`src/06-ai/ai_client.cc`（新，或并入 ai.cc/ai_rpc.cc）**

- `AiMode { kServer, kClient }`；`ai::open_client(Dispatcher&, Ipc&, PeerId hub, PipeId ipc_events)`。
- `on_client_event(Ai&, const Event&)`：处理 `kTypeIpcResponse` 与 `kTypeIpcNotify`；notify 解码 `{"ev","pipe",...}` 后按号段还原负载并 `disp::post` 到业务管道。
- 请求编码：`encode_asr_open/encode_llm/encode_tts/encode_cancel`（纯函数，单测）。
- 同步等待：`pending[RequestId] = {cv, view}`；`asr_open/llm_request/synthesize/cancel` 在 client 模式下发请求、限时等待、返回 `TaskId`。
- `stop`：失败所有 pending、关管道、拒绝新调用。

**竞态修复**

- `start_llm`：先挂 `tmr::after`，再 `send_text`；发送失败撤 timer；`on_llm_text` 首增量撤 timer 的现有逻辑保留。
- 补测试：mock LLM 立即回首增量 + 2 s 后回尾流，断言不被 `kTimeout` 杀掉。

**单 LLM 约束**

- `start_llm` 若已有在飞 LLM，直接回 `kRejected`（或按 `conn` 索引，二选一）；一期选拒绝，匹配「单发请求」。
- 补测试：两个 `llm_request` 第二个失败且第一个不受影响。

### 5.3 P3：05 WAV

**`tools/audio/wav_io.*`**

- 解析/写入 PCM16 WAV；只接受 16k/mono/16bit；非此规格返回明确错误。

**`tools/audio/wav_pcm_shell.*`**

- `PcmShell` 实现：
  - `wait(timeout)`：采集按 `period_frames/sample_rate` 睡眠；播放立即返回。
  - `readi(dst)`：读一块；EOF 后返回 1 s 静音（zeros），之后持续静音直至停止。
  - `writei(src)`：追加到输出 WAV；析构补 RIFF/data 长度。
  - `recover(err)`：no-op。
- 采集壳在 EOF 补静音，让 06 的 `kVadSilenceCutNs=300ms` 能切出最后一句。

**`tools/apps/stio_main.cc`**

- 参数：`--sock`、`--in`、`--out`、`--period-ms`、`--start-on-notify`。
- `ipc::connect(hub)` → hello → `ipc::adopt_data_rings` → 等 `{"op":"start"}` → `stio::attach(capture/playback, events, hub_peer, wav_factory)` → `stio::start`。
- 收到 `{"op":"stop"}` 或 SIGTERM → `stio::stop` → 析构补 WAV 头 → 退出。
- 05 设备事件 411/412 在 v1 只记本地日志，不跨进程转发（P6 可补）。

### 5.4 P4：biz-dialog 完整

**`include/dlg.h`（新）**

- 契约：`SessionId`、`Route`、`DialogSpec`、`Turn`、`Sentence`、`DlgStateInfo`、`DlgErr`。
- 事件：1000 状态 / 1001 轮归档 / 1002 拼句观测 / 1010 空闲 / 1011 看门狗。
- 门面：`create(Dispatcher&, Timer&, Ipc&, Ai&, const DialogSpec&, PipeId events)`、`begin/end/stop`。
- v1 偏差：**不收 `Net&`**（03 未落地，只走本地路）；文档中注明。

**`src/biz-dialog/dlg.cc` + `dlg_internal.h`（新）**

- 数据：`SessionTable`、`DialogSession`、`SentenceState`。
- 收件分流：06 事件（510/511/512/550/551/580/581/500/501/503）、04 模板（1010/1011）、05 音频块（`kTypeIpcDataReady`，`ev.source == stio_peer`）、06 TTS 块（`ev.source == ai_peer`）。
- 上行换封：裸 PCM → `VoiceBlockHeader{peer=src, meta{seq++,is_final=0}, pcm_len}`。
- `on_asr_final`：`build_messages`（system + 历史 + 本轮）→ `llm_request`。
- `on_llm_delta`：`next_sentence`（标点 / `sentence_max` / 流末）→ `synthesize`。
- `on_llm_done`：尾句补送 → `Turn` 归档 → 历史入队裁剪。
- `on_tts_block`：剥 `VoiceBlockHeader` → 写 05 环（裸 PCM）。
- `barge_in`：说话/思考态收 510 → `cancel(llm/tts)` → `Turn(kInterrupted)` → `kListening`。
- `on_idle_timer` / `on_watch`：空闲回 `kIdle`；看门狗兜底话或归档。
- `on_ai_error`：LLM 失败说兜底话；ASR/TTS 失败归档。
- 多轮：`max_history` 保留，出队裁剪；`Turn` 的 `heard/reply/status` 入历史。
- `end/stop`：cancel 在飞、撤模板、投 `kIdle`。

**测试**

- 纯函数：`next_sentence`（中文标点/英文句点/上限/流末）、`build_messages`（persona/system/历史顺序）。
- 机制：进程内 06 + mock 引擎，两轮对话；barge-in 取消 TTS 并起新轮；LLM 失败兜底；TTS 失败归档。
- 观测：1000/1001/1002 事件序列。

### 5.5 P5：星型四进程

**`tools/apps/hub_main.cc`（新）**

- 拉起：为 05/06/dialog 各建一对环 → `fork/exec` → env 传 fd 与 `--sock` → 等 hello → 启动 dialog（或 dialog 等 ready）。
- 监听：`ipc::listen(sock, inbox)`；hello 绑定 `PeerId ↔ role`。
- 转发：
  - `kTypeIpcRequest`：按连接角色路由到 06；`Pending` 表关联原请求；响应回 origin。
  - `kTypeIpcNotify`：06/05→dialog 原样转发；dialog→05 按 `dst` 转发。
  - `kTypeIpcDataReady`：读 `[src][dst]` → 写目标环 → `release`；失败计数。
  - `kTypeIpcBroken`：标记死亡，未决请求回 `kBroken`。
- 生命周期：`--once` 等 dialog 退出或超时；SIGTERM 子进程；`waitpid`；unlink socket。
- 参数：`--in/--out/--engine/--asr-dir/--tts-dir/--reply/--turns/--timeout`。

**`tools/apps/ai_main.cc`（新）**

- `ipc::connect(hub)` → hello → adopt rings → `ai::create`（real 或 mock）→ `ai::serve(ai, hub_peer)` → `disp::run`。
- 真机：`make_sherpa_asr/tts` 按模型目录装配；脚本 LLM 用 `ai::mock::make_scripted_llm`。

**`tools/apps/dialog_main.cc`（新）**

- `ipc::connect(hub)` → hello → adopt rings → `ai::open_client` → `dlg::create` → 等 ready → `dlg::begin(Route{kRouteLocal, mic=7, spk=7, fmt=16k})` → 通知 05 `start`。
- `--turns N` 或空闲超时 → `dlg::end` → 通知 05 `stop` → `dlg::stop` → 退出。

**测试**

- hub 双假 peer 单测：request 代理、notify 转发、data 路由、角色头、环满。
- 四进程 mock e2e：`doll-hub --engine mock --once` 跑通，日志与 out.wav 达标。
- 生命周期：SIGTERM/子进程 kill；无僵尸；socket 清理。

### 5.6 P6：真机联调与加固

- 换 `AiDeps` 为真 ASR/TTS；中文 VITS 配置（`model/tokens/lexicon/dict_dir`、speaker、speed）。
- 测首包时延：ASR 首字、LLM 首增量、TTS 首块、整轮。
- 观察 `tts_write_drops`/`data_drops`；必要时调 `period_frames` 或加流控。
- 失败路径：模型缺失 → 分件 `kTypeAiDead` / `kEngine`；05 断 → `kRouteDown`；LLM 超时 → 兜底话。
- 文档：README 进度、biz-dialog 偏移、02 跨进程落地说明、CI SKIP 规则。

---

## 6. 接口增补汇总

| 文件 | 增补 | 说明 |
|---|---|---|
| `include/ipc.h` | `adopt_data_rings` | 跨进程环继承；只对 rx 挂读单 |
| `src/02-ipc/ipc_internal.h` | `ShmRing` adopt 构造 / `memfd_fd()` / `rx_ring` | 白盒与内部机制 |
| `include/ai.h` | `open_client` / `on_client_event` | 06 客户端半边 |
| `include/ai_mock.h` | `ai::mock::make_*` | 公开 mock 契约 |
| `include/dlg.h` | 1000–1011 契约与 `dlg::` 门面 | v1 不收 `Net` |
| hub hello | `{"hello":"<role>","token":"..."}` | 连接角色绑定 |
| hub 数据头 | `[u8 src][u8 dst]` | 2 字节角色路由，不解释负载 |
| 05 控制 | `{"op":"start"}` / `{"op":"stop"}` | dialog 控制 05 采集/播放 |
| WAV | 16k/mono/16bit PCM | 输入校验；输出同规格 |

---

## 7. 测试计划

| 层 | 用例 | 命令/位置 |
|---|---|---|
| 单元 | 02 环 adopt/seq；06 请求编码；dlg `next_sentence`/`build_messages` | `tests/unit/` |
| 机制 | 02 fork 双进程环；06 RPC client-server；05 WavPcmShell；dlg 两轮/打断 | `tests/mech/` |
| 端到端 | 四进程 mock e2e；真模型 e2e（SKIP） | `tests/e2e/` 或脚本 |
| 故障 | 06 缺席、05 断、模型缺失、环满、SIGTERM | e2e + 机制 |
| 并发 | 02 环 SPSC 压力；hub 多请求并发 | 机制/压力 |

**CI 策略**

- `e2e_dialog_mock`：不需要模型，必须常绿。
- `e2e_dialog_real`：`DOLL_SHERPA_ASR_DIR`/`DOLL_SHERPA_TTS_DIR` 未设置时 SKIP；设置但模型缺失则失败。
- 既有 213 条保持全绿；02 改动不得回归单进程环回用例。

---

## 8. 排期与里程碑

### 8.1 里程碑

| 里程碑 | 内容 | 验收 |
|---|---|---|
| **M0** | P0 + P1 | 模型 smoke；02 双进程环测试绿 |
| **M1** | P2 + P3 | 06 可跨进程 RPC；05 WAV 读写 |
| **M2** | P4 | 进程内 dialog 两轮 + 打断 |
| **M3** | P5 | 四进程 mock e2e 一条命令跑通 |
| **M4** | P6 | 真 ASR/TTS 出声；CI 双轨 |

### 8.2 估算

| 口径 | 人日 | 单人顺序 | 两人并行 |
|---|---|---|---|
| P0–P5（mock e2e） | 26–39 | 5–8 周 | 3.5–5.5 周 |
| P6（真机） | 3–5 | +0.5–1 周 | +0.5–1 周 |
| 合计 | 29–44 | **6–9 周** | **4–6 周** |

关键路径（两人并行）：

```
dev A: P1(02) ──────────────→ P5(hub) ─→ P6
dev B: P3(05) → P4(dialog) ──↗
P0/P2 并行插入
```

> P1 与 P3/P4 可并行；P5 必须等 P1 + P4。P2 的 06 客户端可先于 P4 完成，供 dialog 联调。

---

## 9. 风险与缓解

| # | 风险 | 影响 | 缓解 |
|---|---|---|---|
| R1 | 02 跨进程环 fd 继承/唤醒复杂 | P1/P5 超期 | 先写 fork 双进程最小用例；tx/rx 严格分离；只对 rx 挂读单 |
| R2 | hub 转发 + 背压 | 音频断续/丢块 | 2 字节角色头；`write_data` false 计数；period 0.5 s；短回复 |
| R3 | dialog barge-in 时序 | 误打断/状态卡死 | 机制测注入 510；状态迁移单线程裁决；超时兜底 |
| R4 | 中文 VITS 不兼容/音质差 | P6 返工 | P0 先 `text→wav`；备选 aishell3/英文 amy |
| R5 | 1 MiB 环满 | TTS 丢块 | 06 背压重试 + 观测计数；消费端及时 release |
| R6 | WAV EOF 无信号 | 最后一句不出 | 采集壳 EOF 补 1 s 静音 + VAD；后续再加 `kTypeStreamEnd` |
| R7 | 真模型下载失败 | P6 阻塞 | mock e2e 先验收；模型到位只换 `AiDeps` |
| R8 | 文档漂移误导排期 | 决策错误 | 收尾统一回写 README/Architecture/02 文档 |

---

## 10. 文档偏移与后续

| 项 | 现状 | 处理 |
|---|---|---|
| 02 数据面 | 文档写共享内存，代码单进程环回 | P1 落地后回写 `doc/modules/02-ipc.md`，删除「待落地」 |
| 03 网络 | `Architecture.md` 标 ✅，代码无 | 改成「设计完成，待落地」 |
| biz-dialog | 文档 `create` 含 `Net&` | v1 不收 `Net`，文档注明「03 落地后补」 |
| 05 设备事件 | 411/412 只本地投递 | v1 不跨进程；P6 视需要加 notify 转发 |
| 进程监护 | 本期只拉起+等待 | 重启/退避/SCM_RIGHTS 列为后续 |
| ALSA | 本期 WAV 壳 | 目标板阶段换 `default_pcm_factory`，契约不动 |

---

## 附录 A：构建与运行

```bash
# 依赖（Ubuntu 24.04）
sudo apt install -y build-essential g++-13 cmake catch2 libasound2-dev libboost-dev

# 构建
cmake -S . -B build -DDOLL_WITH_SHERPA=ON
cmake --build build -j"$(nproc)"

# 模型（ASR + 英文 TTS；中文 VITS 需在 P0 扩展脚本）
tools/fetch_sherpa.sh --models

# 测试
ctest --test-dir build --output-on-failure

# mock e2e
./build/tools/doll-hub --in data/hello.wav --out out/reply.wav --engine mock --turns 2 --once

# 真机 e2e
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/<中文VITS目录> \
./build/tools/doll-hub --in data/hello.wav --out out/reply.wav --engine real --once
```

## 附录 B：事件号速查

| 号 | 事件 | 用途 |
|---|---|---|
| 102 | `kTypeIpcNotify` | 06/05 → dialog 事件 |
| 103 | `kTypeIpcDataReady` | 数据面块就绪 |
| 104 | `kTypeIpcBroken` | 传输断连 |
| 106 | `kTypeIpcDataLost` | 数据面 seq 丢块 |
| 510/511/512 | `SpeechBegin/End`、`AsrFinal` | 切句与识别结果 |
| 550/551 | `LlmDelta`、`LlmDone` | LLM 流式与结束 |
| 580/581 | `TtsBegin`、`TtsDone` | TTS 开始/结束 |
| 1000/1001/1002 | `DlgState/TurnEnd/Sentence` | 对话状态、轮归档、拼句观测 |
| 1010/1011 | 空闲、看门狗 | 04 用户事件模板 |

## 附录 C：新增/修改文件清单

**新增**

```
include/ai_mock.h
include/dlg.h
src/06-ai/mock_engines.cc
src/06-ai/ai_client.cc                 # 或并入 ai.cc/ai_rpc.cc
src/biz-dialog/dlg.cc
src/biz-dialog/dlg_internal.h
tools/audio/wav_io.h / wav_io.cc
tools/audio/wav_pcm_shell.h / wav_pcm_shell.cc
tools/apps/hub_main.cc
tools/apps/ai_main.cc
tools/apps/stio_main.cc
tools/apps/dialog_main.cc
tests/mech/test_ipc_xproc.cc
tests/mech/test_dlg_mech.cc
tests/e2e/...                          # 端到端脚本或 Catch2 用例
```

**修改**

```
include/ipc.h
src/02-ipc/ipc_internal.h
src/02-ipc/ipc.cc
include/ai.h
src/06-ai/ai.cc
CMakeLists.txt                         # 静态库 + 可执行目标
doc/modules/02-ipc.md
doc/modules/biz-dialog.md
doc/Architecture.md
README.md
tests/CMakeLists.txt
```

---

## 附录 D：第一周开工清单

1. **P0**：跑 `tools/fetch_sherpa.sh --models`；写一条最小 `sherpa` ASR/TTS smoke（可用 `tests/mech/test_ai_sherpa.cc` 现有用例）；确定中文 VITS 候选并下载。
2. **P1**：写 `tests/mech/test_ipc_xproc.cc` 的 fork 双进程骨架（先失败）；补 `ShmRing` adopt 构造与 `adopt_data_rings`；打通父写子读、子写父读。
3. **P2**：先定义 `include/ai_mock.h` 与 `make_scripted_llm`，让 06 能自动回包；再写 client 模式骨架。
4. **P3/P4**：P3 的 WAV 壳可独立开工；P4 先写 `dlg.h` 契约与 `next_sentence` 纯函数，不等 06。

> 第一周结束的硬指标：**02 双进程环最小用例能跑**；否则 T3 的其余工作都可能建在错误假设上。

---

## 11. 实施回写（2026-12-01）

P2–P5 已落地，并在实现中做了以下收缩/加固（契约头同步更新，详见 `include/ai.h`、`include/dlg.h`、`include/relay.h`）：

- **客户端桩改为异步**：请求带客户端任务号 `hint`（高位命名空间），门面立即返回；`asr_open` 以 502 `kTypeAiOpenAck` 表示建流完成，失败回 500。对话进程收 502 后再放 05 采集，避免开头音频被丢。单发 LLM、首增量超时竞态、单线程池自锁均已处理。
- **数据面角色标签**：为不改 05/06 既有裸负载契约，hub 只对 dialog 侧使用 1 字节 `[role]`（入站源 / 出站目标），叶子按来源角色路由；等价于计划的 `[src][dst]` 语义。
- **多会话**：`SessionTable` 已启用，每会话独立 ASR 流键、历史、定时器与任务归属；本地路 v1 仍共享单 05 采集/播放。
- **05 观测事件**：411/412 经 hub 转发到 dialog 并计数（411 限流约 10 条/秒）；403 跨进程处置留设备置死路径。
- **采集回卷**：WAV 壳支持 `loop_gap_ms`；stio/hub 暴露 `--gap-ms` / `--capture-gap-ms`（默认 5000 ms）。
- **hub 角色表**：读写加锁；01 入队按目的管道分道（每管道 ProducerToken + 串行锁），修复链式转发抖序。
- **测试**：mock/real 四进程 e2e、双跳管道保序、多会话、WAV 回卷、05 事件编码等用例；`ctest` 共 261 条全绿（real 未配置时 SKIP）。
