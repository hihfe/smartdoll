# 智能玩偶


## 环境
运行环境：Ubuntu24
语言：c++23（构建实体；文档旧称 c++24）＋ Lua（规划项，尚未引入）

## 功能
1. 对话
2. 仿生
    - 触摸反馈
    - 体温
    - 呼吸
    - 动作
    - 心跳

## 设计

### 整体架构

主进程采用**Proactor**,控制网络、设备 IO、AI、对话、仿生等子进程（设备 IO 拆**流式 IO**/**事务 IO** 两个进程）；定时用进程内时间堆原语（不设独立定时器进程）
延时设备 IO(I2C,SPI)等由线程代跑、完成后回流事件，防止内核阻塞

#### 架构图

```mermaid
flowchart TD
    subgraph PROC["进程（事件源）"]
        direction LR
        NET["网络 03"]
        DEV["设备 IO 05（拆两进程）<br/>流式 IO：音频·扬声器<br/>事务 IO：传感器·动作·触摸·振动<br/>延时 IO(I2C/SPI) 线程代跑"]
        AI["AI 06"]
        subgraph TALK["对话分支（业务层·独立进程）"]
            T1["① 音频 → 转文字"] --> T2["② 文字 → Socket（LLM）"]
            T2 --> T3["③ Socket（文字）→ 转语音"]
            T3 --> T4["④ 语音 → 扬声器"]
        end
        subgraph BIOG["仿生分支（业务层·独立进程）"]
            BIO["07 设备服务<br/>触摸·呼吸·体温·动作·心跳"]
            BB["biz-bionic 行为调度<br/>触摸决策 · 模式切换 · 对话联动"]
        end
    end

    TMR["时间堆<br/>（进程内原语·04 持有）"]

    subgraph HUB["主进程（中枢·不跑业务）"]
        URING["事件后端<br/>（io_uring / epoll）"] --> QUEUE["queue"]
        QUEUE --> DISP["分发器"]
        DISP -->|管道（队列）| POOL["线程池"]
        POOL --> RELAY["02 星型转发 · 进程监护"]
    end

    NET -->|完成事件| URING
    TMR -->|到期唤醒（timerfd）| URING
    DEV -->|完成事件| URING
    AI -->|完成事件| URING
    TALK -->|完成事件| URING
    BIOG -->|完成事件| URING

    BB -->|"trigger（进程内直调）"| BIO
    TALK -->|"kTypeDlgState(1000)↓ / kTypeDlgCue(1003)↓"| BB
    BB -->|"kTypeBionicSay(1050)↑ / kTypeBionicMode(1051)↑<br/>（02 notify）"| TALK
```

图注：

- **进程**：主进程是**纯中枢**（Proactor：02 星型转发 + 进程监护，不跑业务），控制网络、设备 IO、AI、对话、仿生等子进程——**每个子进程自带一套 01+02+04**（独立事件循环、时间堆、IPC 端点）。设备 IO 拆**流式 IO**（音频、扬声器）与**事务 IO**（传感器、动作、触摸、振动）两个进程，边界按时延预算与内核阻塞特性划（判据见 [modules/05-device-io.md](modules/05-device-io.md)）。其中延时 IO（I2C、SPI）由线程代跑、完成后回流事件，防止内核阻塞。**业务层两分支各一独立进程**：对话分支 = biz-dialog（[modules/biz-dialog.md](modules/biz-dialog.md)）；仿生分支 = 07 设备服务宿主（触摸/呼吸/体温/动作/心跳五类服务）+ biz-bionic 行为调度同进程（[modules/07-bionic.md](modules/07-bionic.md)、[modules/biz-bionic.md](modules/biz-bionic.md)）。
- **定时**：时间堆是进程内原语（04 持有时间堆与定时语义），各进程 04 按堆顶 `timerfd_settime` 设时、到期读完成进事件循环，不设独立定时器进程。
- **事件汇聚**：各子进程的异步完成事件统一经 `事件后端`（01 `Proactor`：io_uring 默认，老内核板回退 epoll，见 [modules/01-dispatcher.md](modules/01-dispatcher.md)），经 `queue` 排队。
- **分发**：`分发器` 从队列取出事件，写入管道（队列），由 `线程池` 消费执行，避免阻塞事件循环。
- **业务**：业务层两路分支、**各一独立进程**——**对话分支**（biz-dialog：四步流水线，自带线程池驱动）、**仿生分支**（07 设备服务 + biz-bionic 行为调度，进程内直调 `bio::trigger`）；两分支互不共享进程，任一分支崩溃不波及另一分支，中枢负责拉起与监护（崩溃后自动重启待落地；仿生进程已装配，一期设备走 mock 宿主）。
- **联动**：对话分支与仿生分支**只经 02 事件联动**（单向 notify、无 RPC）——入 = `kTypeDlgState`(1000) / `kTypeDlgCue`(1003)，出 = `kTypeBionicSay`(1050) / `kTypeBionicMode`(1051)（1050–1099 为仿生行为预留段，见 [modules/biz-bionic.md](modules/biz-bionic.md)）。

#### 进程间通信

主进程与各子进程（对话/仿生/AI/网络/设备 IO）之间按数据特征分通道：

| 通道 | 机制 | 用途 |
|---|---|---|
| 控制面 | Unix Domain Socket（UDS） | 主进程 ↔ 对话/仿生/AI 等子进程的控制指令（对话 ↔ 仿生联动事件经中枢中转） |
| 数据面 | 共享内存（Zero-copy） | 音频流等大块数据传递，避免内存拷贝 |
| 唤醒信号 | eventfd | 数据就绪后唤醒对端事件循环 |

规则：

- 控制面与数据面分离：UDS 只传控制指令，音频流等大块数据走共享内存。
- 共享内存写入完成后，通过 eventfd 唤醒接收方事件循环，读取数据。
- 联动事件（对话分支 ↔ 仿生分支：1000/1003 入、1050/1051 出）走控制面 `notify`——单向、低频、不设往返与超时。

### 技术选型

见 [tech-stack.md](./tech-stack.md)。底座力学件（io_uring/epoll 事件后端、无锁队列、线程池、时间堆）全部使用开源库，自研代码只做编排与业务。

### 业务逻辑

#### 对话分支

语音进、语音出的四步流水线：

1. 音频 → 转文字
2. 文字 → Socket（LLM）
3. Socket（文字）→ 转语音
4. 语音 → 扬声器

```
音频 → 转文字 → 文字 → Socket(LLM) → 文字 → 转语音 → 语音 → 扬声器
```

#### 仿生

1. 触摸 → 不同部位，不同微动
2. 持续呼吸
3. 体温
4. 心跳（每拍一次振动，速率随模式/对话状态）

> 由**独立仿生进程**运行（业务层·仿生分支）：07 服务监听和投递事件，biz-bionic 同进程决策（**每次反射都经行为层**）；与对话分支经 02 事件联动（1000/1003 入、1050/1051 出）。

### 模块设计

自底向上编写：从下往上写，为逻辑调用提供平台。每个模块独立成文，带 C++ 接口定义。

| 层 | 模块 | 文档 | 部署（进程） | 状态 |
|---|---|---|---|---|
| M0 基础层 | 01 事件分发核心（Dispatcher） | [modules/01-dispatcher.md](modules/01-dispatcher.md) | 各进程内（每进程一套 01+02+04） | ✅ |
| M0 基础层 | 02 进程间通信（IPC） | [modules/02-ipc.md](modules/02-ipc.md) | 各进程内 | ✅ |
| M0 基础层 | 04 定时器（Timer，原语级时间堆·语义层） | [modules/04-timer.md](modules/04-timer.md) | 各进程内 | ✅ |
| M1 子进程 | 03 网络（Network） | [modules/03-network.md](modules/03-network.md) | 网络进程 | ✅ HTTP 客户端 + 终端线格式/分帧 + hub 终端事件接线 |
| M1 子进程 | 05 设备 IO（Device IO·流式 IO + 事务 IO 两进程） | [modules/05-device-io.md](modules/05-device-io.md) | 流式 IO 进程、事务 IO 进程 | ✅ 两库已落地；流式/事务进程均已装配（事务侧一期 mock 设备宿主；真机壳待 BOM）；`watch_edge` 已落地 |
| M1 子进程 | 06 AI（ASR/TTS/LLM 对接） | [modules/06-ai.md](modules/06-ai.md) | AI 进程 | ✅ |
| M2 业务层 | 对话分支（biz-dialog·对话编排与决策） | [modules/biz-dialog.md](modules/biz-dialog.md) | 对话进程 | ✅ |
| M2 业务层 | 07 设备服务（Bionic·触摸/呼吸/体温/动作/心跳服务） | [modules/07-bionic.md](modules/07-bionic.md) | **仿生进程** | ✅ 契约与五服务；仿生进程已装配（一期 mock 设备；真机壳待 BOM） |
| M2 业务层 | 仿生行为（biz-bionic·行为调度与触发） | [modules/biz-bionic.md](modules/biz-bionic.md) | **仿生进程**（与 07 同属一个进程：两模块、一进程） | ✅ 已落库并随仿生进程装配 |

> **部署约定**：表按**模块**拆行（一模块一文档），按**部署列**看进程——**07 与 biz-bionic 两行同属仿生进程**。业务层两路分支、**各一独立进程**（对话分支 = biz-dialog 一个模块一个进程；仿生分支 = 07 + biz-bionic 两个模块一个进程），主进程为**纯中枢**（02 星型转发 + 进程监护，不跑业务）；模块边界与号段不因同进程而合并。跨进程联动一律事件（1000/1003 入、1050–1099 出，经中枢中转，见 [modules/biz-bionic.md](modules/biz-bionic.md)）。

> 共享语音契约 `media.h`（音频参数、语音元数据、块 `kind`/`qos`；03/05/06/M2 共用）见 [media.md](./media.md)——纯头文件，不是模块、不占编号。
> 机械性切面 `with.h`（lambda 模拟 AOP around：守护/登记/结案/撤单/重挂/拦截/计数收编进切面，切面统一 `Aspect` 数据形，业务本体只写 lambda）见 [with.md](./with.md)——纯头文件，不是模块、不占编号。
> 策略注册表 `policy.h`（策略 = 行不写分支，`EventDef` 常量即行 + `static_assert` 审查套件）见 [policy.md](./policy.md)——纯头文件，不是模块、不占编号。

