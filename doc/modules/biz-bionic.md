# 仿生行为（biz-bionic）

> 自底向上第四层（M2 业务层，与 [biz-dialog](./biz-dialog.md) 同层、**各一独立进程**）：仿生行为域，一份文档、**部署随独立仿生进程（与 [07](./07-bionic.md) 同进程：07 的壳 + 本模块的行为脑）**——**什么时候做什么**的唯一归属：触摸决策、模式切换、对话联动。07 答"能做什么、怎么做"（服务与库表住彼），本模块答"什么时候做什么"——**每次反射都经行为层决策**，07 不自作主张。与对话分支（[biz-dialog](./biz-dialog.md)，独立进程）**只经 02 事件联动**：入 = `kTypeDlgState`（1000）/`kTypeDlgCue`（1003），出 = `kTypeBionicSay`（1050）/`kTypeBionicMode`（1051）。契约与号段 1050–1099（`kBiz`）在本模块定死；事件循环与投递归 [01](./01-dispatcher.md)，IPC 归 [02](./02-ipc.md)，定时语义归 [04](./04-timer.md)，设备服务归 [07](./07-bionic.md)，设备归 [05](./05-device-io.md)；策略行见 [../policy.md](../policy.md)，机械性切面见 [../with.md](../with.md)。

## 职责

把"信号"翻译成"调度"，对外只交事件联动面：

1. **定义契约**：1050–1099 事件与负载（`BionicSay`/`BionicMode`）、行为决策表与模式表、`bionic::` 管道消费者；与 07 的接口面 = `bio::` 四操作 + 五类事件（**进程内直调/直投**，契约见 [07](./07-bionic.md)）。
2. **触摸决策**：消费 `kTypeTouch`（610，进程内）→ 行为决策表查行 → `bio::trigger`（进程内直调）——"摸了之后干嘛"在此一处收口。
3. **模式切换**：醒/睡/安静 = 一组服务参数（呼吸曲线、体温 target、动作 scale、心跳速率）——查模式表 → `configure`/`trigger` 下发；改表不改代码。
4. **对话联动**：入站消费 `kTypeDlgState`（1000）/`kTypeDlgCue`（1003）（经 02 notify）→ 翻译成服务触发与模式切换；出站以 `kTypeBionicSay`（1050）请求主动说话、`kTypeBionicMode`（1051）广播行为模式——**与 biz-dialog 之间只传事件，不直调函数、不共享会话状态**。
5. **生命周期**：随仿生进程生灭——进程装配时挂行为管道、起初始模式；本模块不持设备句柄、不持 04 堆句柄、不持 02 请求单（联动全 notify 无往返）。

**不负责**：能力执行与库表本体（[07](./07-bionic.md)——滤波/归一化、呼吸曲线、动作库、物理量换算，本模块只按名字引用）；设备字节、ioctl 代跑与看门狗（[05](./05-device-io.md)）；对话编排、"该回什么话"与话术表（[biz-dialog](./biz-dialog.md)——`BionicSay.text` 为空时按 `reason` 查彼处话术）；事件循环、IPC、定时机制本体（01/02/04）。

## 事件契约

```cpp
// ===== bionic.h：契约类型 + 消费面（应用层唯一可见面） =====

// kBiz 号段细分（owner 内政）：1000–1049 对话分支、1050–1099 仿生行为（本模块）。
// 入站事件定义在他模块（号段随主人）：kTypeDlgState 1000 / kTypeDlgCue 1003 见 dlg.h；
// kTypeTouch 610 / kTypeSvcState 600 / kTypeSvcDone 602 见 bio.h（进程内直投，不经 02）。
// 事件定义 = 策略行（policy.h，声明即注册）：满时策略随声明出生，不写分支。

inline constexpr EventDef kTypeBionicSay  {1050, kBiz, Qos::kBlock};   // 主动说话请求（负载 = BionicSay）：仿生 → 对话（02 notify）
inline constexpr EventDef kTypeBionicMode {1051, kBiz, Qos::kBlock};   // 行为模式广播（负载 = BionicMode）：仿生 → 对话/观测（02 notify）
// 1052–1099 预留（手势、多点触控归一化产物等，新增出行随契约）

constexpr uint8_t kModeAwake = 1;   // 清醒（默认）
constexpr uint8_t kModeSleep = 2;   // 睡觉：呼吸/心跳放缓、触摸轻反应、不主动说话
constexpr uint8_t kModeQuiet = 3;   // 安静（预留）：对话压低、不主动说话

constexpr uint8_t kSayScared = 1;   // 被吓到（原因码：语义线索，话术归对话）
constexpr uint8_t kSayHappy  = 2;   // 被摸开心

struct BionicSay {          // kTypeBionicSay 负载
    uint8_t     reason;     // kSay*：主动说话的原因
    std::string text;       // 说话内容；空 = 对话侧按 reason 查自己的话术表（"该回什么话"归对话）
    uint64_t    t_ns;
};

struct BionicMode {         // kTypeBionicMode 负载
    uint8_t  mode;          // kMode*：当前行为模式
    uint64_t t_ns;
};

// ===== 行为决策表与模式表（一期常量表，改表不改代码——同 DialogSpec 精神） =====
constexpr uint8_t kTrigTouch    = 1;   // 触发源：kTypeTouch（610，进程内）
constexpr uint8_t kTrigDlgState = 2;   // 触发源：kTypeDlgState（1000，02）
constexpr uint8_t kTrigDlgCue   = 3;   // 触发源：kTypeDlgCue（1003，02）

struct BehaviorRow {        // 行 = 触发 → 调度（策略值不是分支）
    uint8_t   source;       // kTrig*
    uint32_t  match;        // 匹配键：触摸部位 part / 线索 kind / 会话状态（0 = 通配）
    std::vector<bio::SvcReq> ops;   // 调度序列：按名字引用 07 的曲线/动作（trigger/configure）
};

struct ModeRow {            // 模式表行：模式 → 服务参数集
    uint8_t mode;           // kMode*
    std::vector<bio::SvcReq> setup;  // 进入模式的下发序列（如 sleep：curve=sleepy、target=36.5、rate=sleepy）
};
```

## 数据结构

沿用 01 的设计约定（**外壳函数式、类退居资源聚合体**）：本模块无跨进程门面——"门面"即行为管道消费者与出站事件；类只做资源聚合体，内脏分纯/编排住 `bionic`（实现文件，不跨模块直调）。

```cpp
// ===== bionic.cc：资源聚合体（实现文件） =====

class Bionic {
public:
    PipeId      inbox;      // 行为管道：610/600/602（进程内直投）+ 1000/1003（02 投递）统一进这
    Dispatcher& d;          // 01：投递走它
    Ipc&        ipc;        // 02：与主进程的联动事件收发（1050/1051 出、1000/1003 入，全 notify）
    Bio&        svc;        // 07 本体（同进程）：四操作直调，不见 RPC
    std::vector<BehaviorRow> table;    // 行为决策表（一期常量表）
    std::vector<ModeRow>     modes;    // 模式表
    uint8_t     mode = kModeAwake;
};
```

```cpp
// ===== bionic.cc：内脏自由函数（实现文件，不跨模块直调） =====
namespace bionic {

// ===== 纯函数：查询/变换，无副作用，可直接单测 =====
std::optional<std::vector<bio::SvcReq>> lookup_behavior(const Bionic&, uint8_t source, uint32_t match);
Event  to_event(const BionicSay&, PipeId, uint64_t now_ns);
Event  to_event(const BionicMode&, PipeId, uint64_t now_ns);

// ===== 编排函数：带副作用，动词用命令式 =====
void on_event(Bionic&, const Event&);            // 行为管道消费者：with(ev, …) 按 type 分流
void on_touch(Bionic&, const TouchPoint&);       // 决策表查行 → bio::trigger（进程内直调）
void on_dlg_state(Bionic&, const DlgStateInfo&); // 会话状态 → 联动（查表 → configure/trigger）
void on_dlg_cue(Bionic&, const DlgCue&);         // 语义线索 → 行为触发（预留，随语音命令联动落地）
void switch_mode(Bionic&, uint8_t);              // 模式切换：查模式表 → 逐服务 configure + 投 kTypeBionicMode
void request_say(Bionic&, uint8_t reason, std::string text = {});  // 组 kTypeBionicSay → ipc::notify（经中枢转对话进程）
}
```

## 接口与流水线

本模块与外界只有两面：**进程内**（07 四操作直调 + 五类事件直投）、**进程间**（与主进程 02 notify 四类事件）。07 进程 `connect` 主进程时 `events` = 行为管道——1000/1003 的 notify 到达即直投；`bio::start` 的 `events` 参数同为行为管道（610/600/602 进程内直投）。

### 事件进出面

| 方向 | 事件 | 号 | 载体 | 消费/产生 |
|---|---|---|---|---|
| 入（进程内） | `kTypeTouch` | 610 | 进程内直投 | `on_touch`：决策表 → `bio::trigger` |
| 入（进程内） | `kTypeSvcState` / `kTypeSvcDone` | 600 / 602 | 进程内直投 | 服务状态回执：降级感知、trigger 对账 |
| 入（02） | `kTypeDlgState` | 1000 | `notify` | `on_dlg_state`：会话状态 → 联动 |
| 入（02） | `kTypeDlgCue` | 1003 | `notify` | `on_dlg_cue`：语义线索 → 行为触发（预留） |
| 出（02） | `kTypeBionicSay` | 1050 | `notify` | 主动说话请求 → 对话进程 biz-dialog（经中枢转发，预留） |
| 出（02） | `kTypeBionicMode` | 1051 | `notify` | 模式广播 → 对话联动/观测（预留） |

### 触摸反射（同进程决策，05 ↔ 仿生仍经主进程转发）

```mermaid
sequenceDiagram
    autonumber
    participant D05 as 05 事务进程
    participant T as 07 触摸服务
    participant BIZ as biz-bionic（同进程）
    participant A as 07 动作服务

    D05->>T: 触摸事件（452/450，经主进程转发）
    Note over T: debounce → normalize_touch（code → 部位）
    T->>BIZ: kTypeTouch（摸了左耳，进程内直投）
    Note over BIZ: 行为决策表查行：摸了左耳 → 摆耳
    BIZ->>A: bio::trigger（kSvcMotion，play，wink_ear，进程内直调）
    A->>D05: txio::command（动作库步序，经主进程转发）
    D05-->>A: kTypeActuatorDone（步序推进）
    A-->>BIZ: kTypeSvcDone（seq 对账，进程内直投）
```

### 对话联动（02 事件，双向只 notify）

```mermaid
sequenceDiagram
    autonumber
    participant D as biz-dialog（对话进程）
    participant B as biz-bionic（仿生进程）

    D->>B: kTypeDlgState(1000)（kSpeaking → 压低动作幅度）
    D->>B: kTypeDlgCue(1003)（"跳个舞"命令，预留）
    Note over B: 决策表/模式表查行 → bio::trigger（进程内）
    B->>D: kTypeBionicSay(1050)（被吓到，请求说话）
    B->>D: kTypeBionicMode(1051)（切到睡觉模式）
    Note over D: say 语法糖 / 模式联动（预留，随行为表落地）
```

### 例子：装配 + 触摸反射 + 联动

```cpp
// 仿生进程装配（启动时）：07 本体 + 行为层（同进程）
auto svc = bio::create(*d, *timer, *ip);              // 07 本体：五服务装配
auto bb  = bionic::create(*svc, *d, *ip, 行为管道);    // 行为层：登记 on_event 为行为管道消费者
bionic::switch_mode(*bb, kModeAwake);                 // 初始模式：查模式表 → configure 各服务

// 触摸反射（进程内）：610 → on_touch → lookup_behavior → bio::trigger（直调，无 RPC）
// 对话联动（02）：1000/1003 投行为管道 → on_dlg_* 查表；
//                request_say(*bb, kSayScared) → ipc::notify（经中枢）→ 对话进程 biz-dialog say 语法糖
```

### 与 01/02/04 的对接

| 来源 | 事件 | biz-bionic 怎么处理 |
|---|---|---|
| 07（进程内） | `kTypeTouch` 610 | `on_touch`：决策表查行 → `bio::trigger` |
| 07（进程内） | `kTypeSvcState` 600 / `kTypeSvcDone` 602 | 服务状态/回执：降级感知（落空 ops 跳过）、trigger 对账 |
| 02 | `kTypeIpcNotify`：`kTypeDlgState` 1000 | `on_dlg_state`：会话状态 → 联动（查表 → configure/trigger） |
| 02 | `kTypeIpcNotify`：`kTypeDlgCue` 1003 | `on_dlg_cue`：语义线索 → 行为触发（预留） |
| 01/04 | —（不代跑、不挂表） | 决策查表是轻量纯逻辑，行为管道线程直跑；定时归 07/04 |

## 规则

- **每次反射都经行为层决策**：07 不自作主张——本模块未装配/已 stop 时，触摸只上报不动作（一期），兜底反射表见 [07](./07-bionic.md)「优化预留」。
- **与对话只经事件**：入 = 1000/1003、出 = 1050/1051，一律 02 `notify` 单向（无 RPC 往返、无超时行、不共享 `SessionId` 状态——只作负载字段透传）；不直调 biz-dialog 函数，同理对话不直调 `bio::`。
- **库表归属**：呼吸曲线名/动作名/心率名/部位语义引用自 [07](./07-bionic.md)（按名字，触发消息不带参数细节）；行为决策表与模式表 = 本模块内政（改表不改代码）。
- **心率归调度**：`kSvcHeart` 的速率由本模块按模式/对话状态选择（`trigger rate`）；瞬时加速由下一次模式/状态事件收回，07 不做自动衰减（服务只执行节律，不藏策略）。
- **号段**：本模块占 1050–1099（`kBiz`）——1050 主动说话 / 1051 模式广播，1052–1099 预留；入站事件号段随主人（1000/1003 在 `dlg.h`、600–670 在 `bio.h`）；新增类型在本节扩展并出行（`EventDef` 声明即注册，见 [../policy.md](../policy.md)）。
- **背压**：1050/1051 全 `kBlock`——联动依据不许丢（低频堵不住也丢不起：漏一次 say = 该说话没说话）。
- **生命周期**：随仿生进程生灭（07 `create`/`stop` 装配/拆卸本模块）；模式与两张表是纯数据，进程重启回初始模式（`kModeAwake`），不做原地热迁。
- **线程安全**：行为管道消费**单线程裁决**（决策查表、模式切换、say 组包全在此串行，同 02/03/06 的 inbox 裁决点）；`bio::` 门面任意线程可调（[07](./07-bionic.md) 既有规则）。
- **错误**：不写分支——07 服务降级（600 `kSvcDegraded`）由行为层感知，查表照旧、落空的 ops 跳过不重试；不新增错误源行（错误归属见 [../policy.md](../policy.md)）。
- **优化预留**：兜底反射表（本模块不在场时 07 按表本地反射）；语音命令直通（1003 → 动作/模式的命令行表）；模式自动迁移（温度/时段驱动）；手势识别（多点触控归一化产物，1052+ 出行）。
