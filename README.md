# 智能玩偶 · smartdoll

> 一个跑在 Linux 上的智能玩偶：会听、会说、会呼吸，也会对触摸作出反应。

![C++23](https://img.shields.io/badge/C%2B%2B-23-blue)
![Platform](https://img.shields.io/badge/platform-Ubuntu%2024.04-orange)
![Build](https://img.shields.io/badge/build-CMake-064F8C)
![Tests](https://img.shields.io/badge/tests-490%20ctest-brightgreen)

## 项目简介

smartdoll 是一个**多进程、事件驱动**的智能玩偶系统，目标是在一块 Linux 开发板上同时跑通两条业务线：

- **对话**：麦克风采集 → 语音识别（ASR）→ 大模型（LLM）→ 语音合成（TTS）→ 扬声器播放。
- **仿生**：触摸反馈、呼吸节律、体温控制、动作输出与心跳节律，并能与对话状态联动。

主进程是一个**纯中枢**，不执行业务逻辑；网络、设备 IO（流式/事务）、AI、对话、仿生等能力各自运行在独立子进程中（事务与仿生进程一期走 mock 设备宿主）。任一子进程崩溃都不会波及其它业务，由中枢负责拉起与监护（崩溃后自动重启待落地）。

## 架构

```mermaid
flowchart LR
    subgraph HUB["主进程 · 纯中枢"]
        direction LR
        UR["事件后端<br/>（io_uring / epoll）"] --> Q["无锁队列"]
        Q --> DISP["01 分发器"]
        DISP --> POOL["线程池"]
        POOL --> IPC["02 星型转发<br/>进程监护"]
    end

    subgraph CHILD["子进程"]
        NET["03 网络"]
        SIO["05 流式 IO<br/>音频 · 扬声器"]
        TIO["05 事务 IO<br/>传感器 · 动作 · 触摸"]
        AI["06 AI<br/>ASR · TTS · LLM"]
        DLG["对话分支<br/>biz-dialog"]
        BIO["仿生分支<br/>07 设备服务 + biz-bionic"]
    end

    NET -->|完成事件| UR
    SIO -->|完成事件| UR
    TIO -->|完成事件| UR
    AI -->|完成事件| UR
    DLG -->|完成事件| UR
    BIO -->|完成事件| UR

    IPC <-->|"控制面 UDS · 数据面共享内存 · 唤醒 eventfd"| CHILD
    DLG <-->|"02 事件联动（经中枢）<br/>1000 / 1003 入 · 1050 / 1051 出"| BIO
```

### 设计要点

- **Proactor 事件模型**：所有子进程的异步完成事件统一经事件后端（io_uring 默认，老内核自动回退 epoll，`DOLL_DISP_BACKEND` 可强制）汇入，经无锁队列（按目的管道分道保序）交给分发器与线程池，避免阻塞事件循环。
- **子进程自带底座**：每个子进程各持一套 `01 分发器 + 02 IPC + 04 定时器`，拥有独立事件循环与时间堆。
- **控制与数据分离**：控制指令走 Unix Domain Socket；音频等大块数据走 `memfd + mmap` 共享内存环（零拷贝）；`eventfd` 只负责唤醒。
- **定时器是进程内原语**：`04` 持有时间堆（Boost.Heap），按堆顶用 `timerfd_settime` 设时，到期完成项回到统一收货口，不设独立定时器进程。
- **策略即数据**：事件、单据超时、错误处置、设备机制、重连退避都是注册表里的“行”，代码只查表不写分支；号段与策略在编译期用 `static_assert` 审查。
- **机械动作收进切面**：登记、结案、撤单、重挂、背压、拦截等重复机械动作统一由 `with(切面…, 本体)` 包裹，业务 lambda 只写业务。

## 模块与进度

自底向上建设，每个模块一份设计文档，接口定义在 `include/`。

| 层 | 模块 | 文档 | 代码状态 |
|---|---|---|---|
| M0 基础层 | 01 事件分发核心 | [doc/modules/01-dispatcher.md](doc/modules/01-dispatcher.md) | ✅ 已落地 |
| M0 基础层 | 02 进程间通信（IPC） | [doc/modules/02-ipc.md](doc/modules/02-ipc.md) | ✅ 已落地 |
| M0 基础层 | 04 定时器 | [doc/modules/04-timer.md](doc/modules/04-timer.md) | ✅ 已落地 |
| M1 子进程 | 03 网络 | [doc/modules/03-network.md](doc/modules/03-network.md) | ✅ HTTP 客户端 + 终端线格式/分帧 + hub 终端事件接线 |
| M1 子进程 | 05 设备 IO | [doc/modules/05-device-io.md](doc/modules/05-device-io.md) | ✅ 流式 + 事务 + 事件型 watch/watch_edge；流式/事务进程均已装配；真机壳待 BOM |
| M1 子进程 | 06 AI | [doc/modules/06-ai.md](doc/modules/06-ai.md) | ✅ 契约/编排 + 02 RPC 服务端 + sherpa-onnx（可选）+ 唤醒词 KWS |
| M2 业务层 | 对话分支（biz-dialog） | [doc/modules/biz-dialog.md](doc/modules/biz-dialog.md) | ✅ 四步编排 + 多轮 + 多会话 + barge-in（本地路） |
| M2 业务层 | 07 设备服务 | [doc/modules/07-bionic.md](doc/modules/07-bionic.md) | ✅ 五服务（触摸/呼吸/体温/动作/心跳）+ mock 设备；仿生进程已装配；真机壳待 BOM |
| M2 业务层 | 仿生行为（biz-bionic） | [doc/modules/biz-bionic.md](doc/modules/biz-bionic.md) | ✅ 行为层已落库并随仿生进程装配（mock 设备） |

> 当前仓库以 M0 基础层与 M1 部分模块为主；06 的 ASR/TTS 通过引擎注入缝接入，LLM 经 03 客户端桩走 HTTP/SSE。ASR/TTS 已内置 sherpa-onnx 真机适配层（可选依赖，见下），无动态库时自动回退到桩工厂。

## 目录结构

```text
.
├── include/                 # 契约头文件（应用层唯一可见面）
│   ├── disp.h               # 01 事件分发核心
│   ├── ipc.h                # 02 进程间通信
│   ├── tmr.h                # 04 定时器
│   ├── dev.h / stio.h       # 05 设备契约与流式 IO
│   ├── txio.h               # 05 事务/事件设备门面
│   ├── bio.h                # 07 仿生设备服务契约
│   ├── ai.h                 # 06 AI 域
│   ├── policy.h             # 策略注册表（事件 / 单据 / 错误 / 设备 / 退避）
│   ├── media.h              # 共享语音契约
│   └── with.h               # 机械性切面
├── src/
│   ├── 01-dispatcher/
│   ├── 02-ipc/
│   ├── 03-net/
│   ├── 04-timer/
│   ├── 05-device-io/
│   ├── 06-ai/
│   ├── 07-bionic/
│   └── biz-dialog/
├── tests/
│   ├── unit/                # 纯函数与契约测试
│   ├── mech/                # 机制 / 并发 / 时序测试
│   └── common/              # 夹具与假 PCM 设备
├── doc/                     # 架构、选型、策略、测试规范与模块设计
├── data/                    # 测试/冒烟 WAV 夹具（hello.wav）与 KWS 词表（kws/）
├── tools/                   # WAV 壳、多进程入口、LLM 本地反代与依赖拉取脚本
├── vendor/                  # 无外网环境的底座依赖落点
└── CMakeLists.txt
```

## 快速开始

### 环境要求

- Ubuntu 24.04（其它 Linux 发行版需自行准备依赖）
- `g++-13` 或支持 C++23 的编译器
- CMake ≥ 3.20
- Catch2 v3、ALSA 开发库、Boost 头文件、nlohmann/json 头文件
- `liburing` 与 `moodycamel::ConcurrentQueue` 已随仓库放在 `vendor/sysroot/`，无需联网拉取；`liburing` 可选（缺失时 01 自动走 epoll 后端）

```bash
sudo apt update
sudo apt install -y build-essential g++-13 cmake catch2 libasound2-dev libboost-dev nlohmann-json3-dev
# aarch64 交叉工具链首次构建（自建 GCC 13.3）另需：
sudo apt install -y libgmp-dev libmpfr-dev libmpc-dev
```

### 构建

```bash
cmake -S . -B build
cmake --build build -j"$(nproc)"
```

### 测试

```bash
# 默认/CI：集成用例自动 SKIP
ctest --test-dir build -LE integration --output-on-failure

# 全部真机（sherpa ASR/TTS + 真 LLM，环境齐全时才有实际用例）
ctest --test-dir build -L integration --output-on-failure
```

当前共 **559 个 CTest 条目**（每个目标再整跑一次 epoll；数量以 `ctest --test-dir build -N` 为准；见 `tests/CMakeLists.txt`），覆盖纯函数、契约审查、机制编排、02 RPC/数据面接入、唤醒流、多进程 mock/real e2e、并发与超时收尾，以及板端 Caddy 反代 TLS/SSE 回归。真机与真 LLM 用例打 `integration` 标签，未配置环境时 SKIP，不影响默认构建；环境契约见 [doc/testing.md](doc/testing.md)。

### 多进程对话链路（T3）

```bash
# mock：不依赖模型，CI 常绿
./build/tools/doll-hub \
    --in data/hello.wav --out out/reply.wav --engine mock --turns 2 --once

# 真机：模型存在才跑（CTest 未设置环境变量时 SKIP）
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-zh-hf-fanchen-C \
ctest --test-dir build -R e2e_dialog_real --output-on-failure

# 确定性 LLM 线格式：本地假上游，真实 HTTP/SSE，不需要外网
ctest --test-dir build -R e2e_dialog_llm_wire --output-on-failure

# 真 LLM 冒烟（默认同时跑真 sherpa；DOLL_E2E_ENGINE=mock 可只验证 LLM）
DOLL_LLM_URL=http://127.0.0.1:8080/v1/chat/completions \
DOLL_LLM_MODEL=deepseek-flash \
DOLL_LLM_API_KEY=sk-... \
ctest --test-dir build -R e2e_dialog_llm_real --output-on-failure
```

板上/外接声卡默认仍走 WAV 壳；要出声/收音加 ALSA 参数。BOM 的 AP-0316 USB 声卡
（内置 3W 功放接 3525 扬声器）与采集需指向同一张卡，硬件 AEC 才有效：

```bash
# AP-0316 USB 只把播放换到扬声器：ASR 仍读 WAV，TTS 从扬声器出
# 实体机 RK3568 上 aplay -l 为 card 3: audio [SM15 M1 USB audio]，故 CARD=audio；
# 按实际声卡名/编号替换（也可写 plughw:3,0）
./build/tools/doll-hub --in data/hello.wav --out /tmp/unused.wav \
    --engine real --pcm-out 'plughw:CARD=audio,DEV=0' --turns 1 --once

# USB 声卡全双工（采集和播放都走同一张卡）
./build/tools/doll-hub --in data/hello.wav --out /tmp/reply.wav \
    --engine real --pcm-in 'plughw:CARD=audio,DEV=0' \
    --pcm-out 'plughw:CARD=audio,DEV=0' --turns 1 --once

# 旧 RK809 板载声卡：只播放 / 全双工
./build/tools/doll-hub --in data/hello.wav --out /tmp/unused.wav \
    --engine real --pcm-out default --turns 1 --once
./build/tools/doll-hub --in data/hello.wav --out /tmp/reply.wav \
    --engine real --alsa --turns 1 --once
```

`doll-stio` 会从 `--pcm-in/--pcm-out` 的 `CARD=...` 或数字 `hw:N` 推导 mixer 控制卡；
播放音量按 `Master` → `PCM` → `Speaker` → `Headphone` 依次查找并解除静音，采集音量按
`Mic` → `Capture` → `Mic Capture` → `Digital Capture` 依次查找并解除静音、拉到最大，也支持
`DOLL_ALSA_CARD`（如 `CARD=AP0316` 或 `hw:1`）、`DOLL_ALSA_PLAYBACK_CONTROL`、
`DOLL_ALSA_CAPTURE_CONTROL` 覆盖。RK809 的 `Playback Path`（默认 `HP`）与
`Capture MIC Path`（默认 `Main Mic`）仍按 `DOLL_ALSA_PLAYBACK_PATH` /
`DOLL_ALSA_CAPTURE_PATH` 设置（`DOLL_ALSA_CAPTURE_PATH` 显式设为空字符串时跳过采集枚举；
`DOLL_ALSA_PLAYBACK_PATH` 缺省或为空仍回退 `HP`）；USB 声卡没有这些 board 控件时静默跳过。播放默认软件增益改为 1.0（USB 内置功放不削波，`DOLL_ALSA_GAIN` 可调），
采集默认 2.0（RK809）；AP-0316 + 6027 实测采集增益需 12.0（板端脚本 `--mic usb` 自动使用，
可用 `DOLL_ALSA_CAPTURE_GAIN` 覆盖）。播放短写按偏移续写完整块，停止时 `drain` 排空 ALSA 缓冲再关闭。
已在 RK3568 实体机（`plughw:CARD=audio,DEV=0`）验证：模拟引擎播放 800ms、真 ASR/真 LLM/真 TTS 播放 14473ms，
以及真实 6027 麦克风 → 真 ASR → 真 LLM（本地 Caddy 反代）→ 真 TTS → USB 扬声器完整链路，
`doll-hub` 均 `exit=0`；采集 40.5s 零丢块，播放 13.2s 零丢块（1 次 xrun 自愈）。

耳机麦克风/耳机出声：`DOLL_ALSA_PLAYBACK_PATH=HP`，
`DOLL_ALSA_CAPTURE_PATH='Hands Free Mic'`。RK809 的 `hw:0,0` 采集只接受 2 声道起，
直接 `arecord` 调试请用 `-D default`（plug 插件会做单声道转换），不要用 `hw:0,0 -c 1`。

板端语音自测脚本（真引擎、真模型、本地 Caddy 反代均为默认）：

```bash
# 源码树
tools/board_voice_test.sh --turns 1 --output hp --mic headset

# 板端已放置同一脚本
/opt/doll/board_voice_test.sh --turns 1 --output hp --mic headset
/opt/doll/board_voice_test.sh --turns 1 --output spk --mic headset
/opt/doll/board_voice_test.sh --check          # 只检查环境，不启动
```

`--output` 支持 `hp` / `spk` / `both` / `hp-no-mic`，`--mic` 支持 `headset` / `main` / `usb`；
AP-0316 USB 声卡加 `--pcm 'plughw:CARD=audio,DEV=0'`（按实际声卡名，自动推导控制卡，默认播放增益 1.0）；
BOM 声卡麦克风显式用 `--mic usb --pcm 'plughw:CARD=audio,DEV=0'`（跳过 RK809 采集路径枚举，
由 stio 的 USB capture mixer 打开 `Mic Capture` 采集开关/音量；默认采集增益 12.0 按 6027 实测，
可用 `--capture-gain` 或 `DOLL_ALSA_CAPTURE_GAIN` 覆盖）；其他参数（模型、反代、真引擎）不用传。

`doll-hub` 拉起 `doll-stio`（05 WAV 采集/播放）、`doll-txio`（05 事务 IO mock 宿主）、
`doll-net`（03 HTTP 客户端）、`doll-ai`（06 ASR/TTS/LLM 报文语义）、`doll-dialog`（biz-dialog）、
`doll-bionic`（07 五服务 + biz-bionic，mock 设备）六个子进程；
控制面走 UDS，音频走 fork 继承的共享内存环。`--engine mock` 时 ASR/TTS 进程内 mock，
LLM 由 `doll-net --mock` 回脚本 SSE；`--engine real` 走 sherpa-onnx，LLM 在给定
`--llm-url` 时经 03 真连本地反代，否则仍走 03 mock。
对话侧为异步 RPC 桩（客户端发任务号，asr_open 以 502 回执建流），支持多会话与
`--capture-gap-ms`（采集回卷前静音，默认 5000 ms）驱动的多轮 demo。

终端接入：`doll-net --listen <port>`（hub 参数 `--terminal-port <port>`）监听终端 TCP；
201/202/203 经 hub 以 `dst=dialog` 转 M2，终端语音块走 02 数据面并并入 ASR，
TTS 语音按终端路回封 `NetVoiceBlock` 发回终端；`command=begin/end` 建/结终端会话。

加 `DOLL_TRACE=1` 可打印“采集 → ASR → LLM → TTS → 播放”各中间步骤耗时（模型加载、
句尾→ASR 终稿、首 token、首块 PCM、首响延迟、整链总时长）；`tests/e2e/` 下相关脚本
默认开启并校验这些步骤，详见 [doc/timing.md](doc/timing.md)。

加 `DOLL_LOG_FILE=/tmp/doll.log` 可把关键信息（错误收口、断连、重连、定时到期、轮次归档、
进程退出）写入日志文件，hub 与四个子进程共用一个文件、行不撕裂；不设则零输出，详见
[doc/log.md](doc/log.md)。

### 唤醒词（可选）

唤醒流常驻 06 AI 进程，空闲时麦克风只跑 KWS；命中后对话进程才 `asr_open` 开会话，之后的 ASR→LLM→TTS 链路不变。

```bash
# 拉取中文 KWS 模型（与 ASR/TTS 同库）
tools/fetch_sherpa.sh --kws-model wenetspeech

# 真机：唤醒开启即必须就位（模型缺失 → doll-ai 直接退出）
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-icefall-zh-aishell3 \
./build/tools/doll-hub --in data/hello.wav --out out/wake.wav \
    --engine real --wake \
    --asr-dir vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
    --tts-dir vendor/sherpa/models/vits-icefall-zh-aishell3 \
    --kws-dir vendor/sherpa/models/sherpa-onnx-kws-zipformer-wenetspeech-3.3M-2024-01-01 \
    --kws-keywords data/kws/keywords.txt \
    --turns 1 --once
```

- 词表格式与所用模型 `tokens.txt` 对齐（`<tokens> @<显示文本>`），示例见 `data/kws/README.md`。
- `--wake-mock` 用脚本 KWS 跑 e2e（无需模型）：`ctest -R e2e_dialog_wake_mock`。
- 调参：`--kws-threshold`、`--kws-score`、`--kws-cooldown-ms`、`DOLL_KWS_THREADS`。
- 基准：`./build/tools/doll-kws-bench --kws-dir <dir> --keywords <file> data/hello.wav`。

### 真 LLM（本地反代 + 03 HTTP 客户端）

TLS 由本地反代终结，03/06 只对 `http://127.0.0.1:8080` 说明文 HTTP。DeepSeek 示例：

```bash
# 终端 A：起反代（Caddy 统一注入 Authorization；需要 vendor/caddy 或 PATH 里的 caddy）
DOLL_LLM_API_KEY=sk-... tools/caddy/run_llm_proxy.sh

# 终端 B：跑一轮真 LLM（不要在 hub 环境里再放 key）
# 真回复通常较长，采集回卷间隔调到 30s，避免 WAV 壳回卷触发 barge-in
./build/tools/doll-hub \
    --in data/hello.wav --out out/reply.wav --engine real --turns 1 --once \
    --capture-gap-ms 30000 \
    --llm-url http://127.0.0.1:8080/v1/chat/completions \
    --llm-model deepseek-flash
```

反代只终结 TLS 并转发；`Authorization` 由反代注入，03/06 只对 `127.0.0.1` 说明文 HTTP。
DeepSeek 兼容 OpenAI 的 `/v1/chat/completions` 与 SSE；服务端实际模型名以其响应中的
`model` 为准。换上游用 `DOLL_LLM_UPSTREAM` / `DOLL_LLM_UPSTREAM_HOST`，换模型用
`--llm-model`；配置唯一入口是 `tools/caddy/Caddyfile`。

板端不保证现成反代运行时，用仓库的 Caddy 静态包；反代只监听回环、统一注入 key，
并随程序带 CA 根证书：

```bash
tools/fetch_caddy.sh --arch aarch64
tools/package_llm_proxy.sh --arch aarch64
# 按 out/llm-proxy-board/README.md 安装到 /opt/doll/llm-proxy

# 板端：key 只给反代；doll-hub 不要带 DOLL_LLM_API_KEY
set -a; . /etc/doll-llm-proxy.env; set +a
/opt/doll/llm-proxy/bin/run_llm_proxy.sh

export LD_LIBRARY_PATH=/opt/doll/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
./doll-hub --in data/hello.wav --out out/reply.wav --engine real --turns 1 --once \
    --llm-url http://127.0.0.1:8080/v1/chat/completions --llm-model deepseek-flash
```

`doll-hub` 会把完整 `environ` 透传给子进程，所以 key 不能放在 hub 的环境里；反代
注入后 06 不需要 `DOLL_LLM_API_KEY`。Caddy 配置必须保留 `flush_interval -1`
（SSE 禁缓冲）与 `Accept-Encoding: identity`。反代回归：

```bash
ctest --test-dir build -R e2e_llm_proxy_caddy --output-on-failure
```

真 LLM 冒烟可走 CTest；不给 `DOLL_LLM_URL` 而给 `DOLL_LLM_UPSTREAM` 时，脚本会自己
拉起 `tools/caddy/run_llm_proxy.sh`（需要 Caddy 与 `DOLL_LLM_API_KEY`）并在结束时清理：

```bash
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-zh-hf-fanchen-C \
DOLL_LLM_UPSTREAM=https://api.deepseek.com \
DOLL_LLM_API_KEY=sk-... \
ctest --test-dir build -R e2e_dialog_llm_real --output-on-failure
```

`doll-hub` 拉起 `doll-net`（03 HTTP 客户端）；06 只组请求体 JSON / 解析 SSE，
`connect`/`send_http` 经 02 到 03，03 负责 DNS/TCP/状态行/头/chunked/keep-alive/
读空闲超时与断连重连。e2e 脚本可用 `DOLL_LLM_URL` / `DOLL_LLM_MODEL` 打开真 LLM；
未设置时 LLM 仍走 03 mock，ASR/TTS 走 sherpa-onnx。

### 真机 ASR / TTS（可选）

06 通过 `ai::make_sherpa_asr` / `ai::make_sherpa_tts` 装配 sherpa-onnx。库与模型可放
`vendor/sherpa/`（不入库）：

```bash
tools/fetch_sherpa.sh --models      # ASR + 默认中文 TTS（fanchen-C）
cmake -S . -B build -DDOLL_WITH_SHERPA=ON
cmake --build build -j"$(nproc)"

DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-zh-hf-fanchen-C \
DOLL_SHERPA_TTS_OUT=/tmp/doll-reply.wav \
ctest --test-dir build -R test_ai_sherpa --output-on-failure
```

`DOLL_SHERPA_TTS_OUT` 可选，设置后把 TTS 结果写成 16k/mono/16bit WAV 供试听；ASR 输入
默认用 `data/hello.wav`，也可用 `DOLL_SHERPA_ASR_WAV` 指定。中文 TTS 回退候选
轻量中文默认 `vits-icefall-zh-aishell3`（22.05 kHz，32MB）用
`tools/fetch_sherpa.sh --models --tts-model icefall` 获取；回退 `vits-zh-aishell3`（原生 8 kHz）与
英文回退 `vits-piper-en_US-amy-low` 用 `--tts-model aishell3|amy`。

ASR 换模型族不需要改代码：`doll-ai` 按目录内容自动识别（三件套 → transducer，
`model*.onnx` → paraformer），也可用 `--asr-type` 或 `DOLL_SHERPA_ASR_TYPE` 强制。
各模型落独立目录，原 paraformer 目录保留，切回只需指回旧目录：

```bash
tools/fetch_sherpa.sh --models --preset lite                   # 轻量档：zipformer-multi-zh + icefall
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-zipformer-multi-zh-hans-2023-9-2 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-icefall-zh-aishell3 \
DOLL_SHERPA_TTS_OUT=/tmp/doll-reply.wav \
ctest --test-dir build -R test_ai_sherpa --output-on-failure
```

RK3568（aarch64 / glibc 2.35）交叉：

```bash
tools/fetch_sherpa.sh --arch aarch64                           # 动态库 → vendor/sherpa/lib-aarch64/
tools/fetch_sherpa.sh --models --preset lite                   # 模型与架构无关，可复用
tools/build_arm64.sh all                                       # sysroot + binutils + GCC 13 + 构建 → build-arm64/

# 到板第一步：不加载模型，验证二进制/动态库/GLIBC 链路
tools/smoke_arm64.sh

# 板上基准：RTF / 峰值 RSS / 模型加载耗时 / TTS 首块
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-zipformer-multi-zh-hans-2023-9-2 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-icefall-zh-aishell3 \
    tools/bench_sherpa.sh
```

> 目标板 RK3568（4×Cortex-A55 / 2GB / Buildroot glibc 2.35 / 内核 4.19）。
> 内核 4.19 无 io_uring，交叉构建不链 liburing，01 自动走 epoll。
> 工具链是自建 GCC 13.3 + binutils 2.42 + Debian bullseye arm64 sysroot（glibc 2.31），
> 二进制静态链 libstdc++/libgcc，max GLIBC ≤ 2.31，板上 2.35 可直接运行。
> **不要**直接使用 Ubuntu 24.04 的 `g++-13-aarch64-linux-gnu`：其预编译 libstdc++ 按 glibc 2.39
> 构建，会引入 `GLIBC_2.36/2.38` 符号，板上 2.35 无法装载。
>
> aarch64 官方 sherpa 库只要求 GLIBC_2.17 / GLIBCXX_3.4.19，板上 glibc/libstdc++ 满足，
> 无需额外改写版本需求。部署时把 `libsherpa-onnx-c-api.so`、`libonnxruntime.so`
> 与模型一并放到板上，并设 `LD_LIBRARY_PATH` 指向这些 `.so` 所在目录。
>
> RK3568 实测：ASR `paraformer-small` int8 **RTF 0.174**；TTS `vits-icefall-zh-aishell3` 首块
> **1.91s（1 线程）/ 0.97s（4 线程）**，完整 real 链路 ASR 终稿 **0.47s**、TTS 首块 **1.15s**、
> 说完→首播 **1.64s**，已进入 1.5s/5s 预算。TTS 线程默认 `min(4, CPU 核数)`，ASR 默认 1；
> 可用 `DOLL_SHERPA_ASR_THREADS` / `DOLL_SHERPA_TTS_THREADS` 覆盖。

未放动态库时 CMake 自动编译桩工厂（返回 `kEngine`），既有测试不受影响；真机用例在未设置
上述环境变量时 SKIP。版本锁定、模型目录布局与手工冒烟命令见 [vendor/sherpa/README.md](vendor/sherpa/README.md)。

> 若系统已安装 `liburing-dev` 与 `libconcurrentqueue-dev`，也可以改用系统包；默认构建优先使用 `vendor/sysroot/`，详见 [vendor/README.md](vendor/README.md)。

## 文档索引

| 文档 | 内容 |
|---|---|
| [doc/Architecture.md](doc/Architecture.md) | 整体架构、进程划分、业务流水线 |
| [doc/tech-stack.md](doc/tech-stack.md) | 技术选型、依赖引入方式与放弃记录 |
| [doc/policy.md](doc/policy.md) | 策略注册表：事件号段、超时、错误处置、设备与退避 |
| [doc/with.md](doc/with.md) | 机械性切面：`with(切面…, 本体)` 的设计与标准切面库 |
| [doc/media.md](doc/media.md) | 共享语音契约 `media.h` |
| [doc/timing.md](doc/timing.md) | 链路计时：`DOLL_TRACE` 阶段耗时与读数方法 |
| [doc/testing.md](doc/testing.md) | Arrange-Act-Assert 三段式测试规范 |
| [doc/modules/](doc/modules/) | 各模块设计文档（职责、契约、机制、规则） |
| [doc/bom.md](doc/bom.md) | 硬件 BOM（持续补充） |

**建议阅读顺序**：`Architecture.md` → `tech-stack.md` → `policy.md` / `with.md` → 感兴趣的模块文档。

## 技术栈

| 领域 | 选型 |
|---|---|
| 语言 | C++23（文档中称为 C++24，`g++-13` 实际使用 `-std=c++23`） |
| 构建 | CMake |
| 异步事件 | 事件后端：liburing（io_uring，默认）/ epoll（老内核回退，同一 `Proactor` 门面） |
| 无锁队列 | moodycamel::ConcurrentQueue |
| 线程池 | BS::thread_pool |
| 定时器 | Boost.Heap（`d_ary_heap`）+ timerfd |
| IPC | UDS + `memfd_create`/`mmap` 共享内存 + eventfd |
| 设备 IO | libperiphery（可选，找到 c-periphery 即编入）、ALSA |
| AI | sherpa-onnx（可选，缺失时编译桩）、nlohmann/json |
| 脚本扩展 | Lua + sol2（规划中） |
| 测试 | Catch2 v3 |

## 开发约定

- **先文档后代码**：模块职责、契约与规则先写进 `doc/modules/`，再落实现。
- **门面自由函数 + 资源聚合体**：应用层只见 `include/` 中的契约与 `disp::` / `ipc::` / `tmr::` 等门面，不见类与库类型。
- **策略只增行不增分支**：新增事件/单据/错误源必须在 `policy.h` 中出行，否则编译期审查不通过。
- **切面准入**：机械性且重复 ≥ 2 处才进 `with.h`；业务分支留在本体。
- **测试三段式**：每个 `TEST_CASE` 的 Arrange / Act / Assert 各由一个具名 lambda 承载，详见 [doc/testing.md](doc/testing.md)。

## Roadmap

- [x] 01 事件分发核心 + 04 定时器 + 02 IPC
- [x] 05 流式设备 IO（采集 / 播放 / 共享内存环）
- [x] 06 AI 域契约、任务编排、mock 引擎与 02 RPC 服务端
- [x] 05 事务 IO（DeviceShell 注入缝、看门狗、事件型 watch/watch_edge + 独立进程；libperiphery 真壳待 BOM）
- [x] 03 网络 HTTP 客户端（LLM 文本流、重连退避、02 RPC/客户端桩）
- [x] 03 终端线格式/accept/消息/语音帧（12B 头 + JSON + PCM）
- [x] 03 hub 终端事件接线（201/语音块到 M2）
- [x] 07 仿生设备服务（触摸/呼吸/体温/动作/心跳五服务 + mock 设备）
- [x] biz-bionic 行为调度（触摸决策 / 模式切换 / 对话联动；随仿生进程装配）
- [x] 对话分支 biz-dialog 四步流水线（WAV 本地路 + 多轮 + barge-in）
- [x] 唤醒词：sherpa KWS 常驻流 + 515 → 空闲开会话（mock/真机可选）
- [x] 主进程拉起与等待（hub 星型转发 + 多进程 mock/real e2e）
- [ ] 主进程崩溃重启 / SCM_RIGHTS 重连
- [x] ALSA 扬声器播放路径（AP-0316 USB：RK3568 实体机模拟引擎与真 ASR/LLM/TTS 播放均通过）
- [x] ALSA 麦克风采集路径（AP-0316 USB + 6027 真实麦克风：真 ASR → 真 LLM → 真 TTS → USB 扬声器完整链路通过）
- [ ] 真机接入：其余硬件 BOM（sherpa-onnx 已可选接入）

## 许可证

本项目尚未指定开源许可证。如需商用或二次分发，请先联系作者。
