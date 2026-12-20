# 仿生行为（biz-bionic）

> **状态：已落地**——`src/biz-bionic/` 与 `include/bionic.h` 已创建，1050–1052 事件行已落地；行为层已随 `doll-bionic` 仿生进程装配（一期设备走 mock 宿主）。

> 自底向上第四层（M2 业务层，与 [biz-dialog](./biz-dialog.md) 同层、**各一独立进程**）：仿生行为域，一份文档、**部署随独立仿生进程（与 [07](./07-bionic.md) 同进程：07 的壳 + 本模块的行为脑）**——**什么时候做什么**的唯一归属：触摸决策、模式切换、对话联动。07 答"能做什么、怎么做"（服务与库表住彼），本模块答"什么时候做什么"——**每次反射都经行为层决策**，07 不自作主张。与对话分支（[biz-dialog](./biz-dialog.md)，独立进程）**只经 02 事件联动**：入 = `kTypeDlgState`（1000）/`kTypeDlgCue`（1003），出 = `kTypeBionicSay`（1050）/`kTypeBionicMode`（1051）；`kTypeBionicModeTimer`（1052）只是进程内 04 定时模板事件，不经 02。契约与号段 1050–1099（`kBiz`）在本模块定死；事件循环与投递归 [01](./01-dispatcher.md)，IPC 归 [02](./02-ipc.md)，定时语义归 [04](./04-timer.md)（本模块持且仅持模式 TTL 一个句柄），设备服务归 [07](./07-bionic.md)，设备归 [05](./05-device-io.md)；策略行见 [../policy.md](../policy.md)，机械性切面见 [../with.md](../with.md)。

## 职责

把"信号"翻译成"调度"，对外只交事件联动面：

1. **定义契约**：1050–1099 事件与负载（`BionicSay`/`BionicMode`/`BionicModeTimer`）、动作与触发器（`Action`/`Trigger`）、行为表与模式表（`BehaviorRow`/`ModeExit`/`ModeRow`）、`bionic::` 管道消费者；与 07 的接口面 = `bio::` 四操作 + 五类事件（**进程内直调/直投**，契约见 [07](./07-bionic.md)）。
2. **触摸决策**：消费 `kTypeTouch`（610，进程内）→ 按触发条件查行为表 → 顺序执行 `then` 动作列表（`kActEnterMode` / `kActBioConfigure` / `kActBioTrigger` / `kActSay`，生物操作进程内直调）——"摸了之后干嘛"在此一处收口。
3. **模式切换**：醒/睡/安静/惊吓/舒服 = 一组服务参数（呼吸曲线、体温 target、动作 scale、心跳速率）——查模式表 `enter` 序列下发；`exit` 有值即挂 04 TTL，到期自动切 `next_mode`；改表不改代码。
4. **对话联动**：入站消费 `kTypeDlgState`（1000）/`kTypeDlgCue`（1003）（经 02 notify）→ 查行为表翻译成动作/模式；出站以 `kTypeBionicSay`（1050）请求主动说话、`kTypeBionicMode`（1051）广播行为模式——**与 biz-dialog 之间只传事件，不直调函数、不共享会话状态**。惊慌/受惊等语气由对话侧按 `reason` 话术与当前模式风格实现（见 [biz-dialog](./biz-dialog.md)）。
5. **生命周期**：随仿生进程生灭——进程装配时挂行为管道、起初始模式；本模块持有且仅持有模式 TTL 一个 04 句柄（`tmr::after`），不持设备句柄、不持 02 请求单（联动全 notify 无往返）。

**不负责**：能力执行与库表本体（[07](./07-bionic.md)——滤波/归一化、呼吸曲线、动作库、物理量换算，本模块只按名字引用）；设备字节、ioctl 代跑与看门狗（[05](./05-device-io.md)）；对话编排、"该回什么话"与话术/语气风格（[biz-dialog](./biz-dialog.md)——`BionicSay.text` 为空时按 `reason` 查彼处话术表，`kTypeBionicMode` 当前模式决定彼处 system 风格）；事件循环、IPC、定时机制本体（01/02/04）。

## 事件契约

```cpp
// ===== bionic.h：契约类型 + 消费面（应用层唯一可见面） =====

// kBiz 号段细分（owner 内政）：1000–1049 对话分支、1050–1099 仿生行为（本模块）。
// 入站事件定义在他模块（号段随主人）：kTypeDlgState 1000 / kTypeDlgCue 1003 见 dlg.h；
// kTypeTouch 610 / kTypeSvcState 600 / kTypeSvcError 601 / kTypeSvcDone 602 / kTypeTempReport 670
// 见 bio.h：五类事件均进程内直投行为管道，不经 02；本模块消费 610/600/602，601/670 忽略（预留观测）。
// 事件定义 = 策略行（policy.h，声明即注册）：满时策略随声明出生，不写分支。

inline constexpr EventDef kTypeBionicSay       {1050, kBiz, Qos::kBlock};   // 主动说话请求（负载 = BionicSay）：仿生 → 对话（02 notify）
inline constexpr EventDef kTypeBionicMode      {1051, kBiz, Qos::kBlock};   // 行为模式广播（负载 = BionicMode）：仿生 → 对话/观测（02 notify）
inline constexpr EventDef kTypeBionicModeTimer {1052, kBiz, Qos::kBlock};   // 模式 TTL 到期（负载 = BionicModeTimer）：04 模板 → 行为管道（进程内）
// 1053–1099 预留（手势、多点触控归一化产物等，新增出行随契约）

constexpr uint8_t kModeAwake  = 1;   // 清醒（默认）
constexpr uint8_t kModeSleep  = 2;   // 睡觉：呼吸/心跳放缓、触摸轻反应、不主动说话
constexpr uint8_t kModeQuiet  = 3;   // 安静：对话压低、不主动说话
constexpr uint8_t kModeScared = 4;   // 受惊（限时模式：进入惊吓动作与受惊说话，exit 到期回普通）
constexpr uint8_t kModeComfort = 5;  // 舒服（限时模式：醒时被摸进入舒服动作与开心说话，exit 到期回清醒）

constexpr uint8_t kSayScared   = 1;  // 被吓到（原因码：语义线索，话术归对话）
constexpr uint8_t kSayHappy    = 2;  // 被摸开心
constexpr uint8_t kSayRelieved = 3;  // 缓过来/恢复普通（可选：超时恢复时说一句）

struct BionicSay {          // kTypeBionicSay 负载
    uint8_t     reason;     // kSay*：主动说话的原因
    std::string text;       // 说话内容；空 = 对话侧按 reason 查自己的话术表（"该回什么话"归对话）
    uint64_t    t_ns;
};

struct BionicMode {         // kTypeBionicMode 负载
    uint8_t  mode;          // kMode*：当前行为模式
    uint64_t t_ns;
};

struct BionicModeTimer {    // kTypeBionicModeTimer 负载
    uint8_t  mode;          // 到期模式（与 Trigger.match 对齐，用于迟到/旧定时器校验）
    uint64_t t_ns;
};

// ===== 行为决策表与模式表（一期常量表，改表不改代码——同 DialogSpec 精神） =====
constexpr uint8_t kTrigTouch     = 1;   // 触发源：kTypeTouch（610，进程内）
constexpr uint8_t kTrigDlgState  = 2;   // 触发源：kTypeDlgState（1000，02）
constexpr uint8_t kTrigDlgCue    = 3;   // 触发源：kTypeDlgCue（1003，02）
constexpr uint8_t kTrigModeTimer = 4;   // 触发源：kTypeBionicModeTimer（1052，进程内 04）

// ===== 共用：动作（统一 configure / trigger / say / 切模式）=====
enum ActKind : uint8_t {
    kActBioConfigure = 1,
    kActBioTrigger   = 2,   // 对应 07 动词表 trigger 查表键（configure 动词走 kActBioConfigure）
    kActSay          = 3,
    kActEnterMode    = 4,
};

struct Action {
    uint8_t      kind;     // kAct*
    bio::SvcReq  bio;      // kActBio*
    uint8_t      mode;     // kActEnterMode
    uint8_t      reason;   // kActSay：kSay*；text 缺省，话术归对话
};

// 行为表 = 条件 + 动作列表（策略值不是分支）
struct Trigger {
    uint8_t  source;     // kTrig*
    uint32_t match;      // part / 会话状态 / 线索 kind / 到期模式；0 = 通配
    uint8_t  kind;       // TouchDown / TouchUp；0 = 通配（非触摸源填 0 不解释）
    uint32_t mode_mask;  // 允许的当前模式位图（bit(mode)）；0 = 任意
};

struct BehaviorRow {
    Trigger             when;
    std::vector<Action> then;   // 按顺序执行：切模式、生物操作、说话
};

// 模式行 = 进入序列 + 可选限时退出（ttl/next 成对出现）
struct ModeExit {
    uint32_t ttl_ms;      // 必 > 0
    uint8_t  next_mode;
};

struct ModeRow {
    uint8_t                 mode;   // kMode*
    std::vector<Action>     enter;  // 进入模式的下发序列（复用 Action；只放 kActBioConfigure / kActBioTrigger）
    std::optional<ModeExit> exit;   // 空 = 常驻；有值 = 限时自动切
};
```

约定：
- `ModeRow.enter` 只允许 `kActBioConfigure` / `kActBioTrigger`（`kActSay` 与 `kActEnterMode` 住 `BehaviorRow.then`，避免模式表递归切模式）。
- `Action` 的 `kActSay` 只携带 `reason`；`BionicSay.text` 保留透传口（为空 = 对话侧按 `reason` 查话术表）。若同一原因需按部位说不同话，拆多个 `kSay*` 原因码或扩展 `Action` 文本字段（随契约变更）。
- `BehaviorRow.when` 匹配顺序：精确 `match`/`kind` 优先于 0 通配，`mode_mask == 0` 或 `mode_mask & (1u << 当前模式)` 成立；**首个命中即停**，不叠加多行（避免一次触摸触发多套动作/多次说话）。
- 动作列表顺序执行：`kActEnterMode` 先切模式并广播 1051，再执行后续生物操作/`kActSay`，保证对话侧收到模式先于说话请求。
- 查表未命中（`lookup_behavior` 返回 `nullptr`）：不动作、不报错，丢弃并计数；`on_touch`/`on_dlg_state`/`on_dlg_cue` 同此缺省。
- 行为层下发的 `bio::SvcReq.seq` 恒为 0（不设 pending 账本、不对账，`602` 仅作完成观测）；07 服务降级由 `600 kSvcDegraded` 维护 `degraded_mask`，降级/落空的 Bio 动作在 `execute_action` 跳过、不重试。

## 数据结构

沿用 01 的设计约定（**外壳函数式、类退居资源聚合体**）：对外仅 `bionic.h` 装配门面（`create`/`stop`/`enter_mode`）——**由仿生进程入口装配，07 不装配行为层**；"门面"即行为管道消费者与出站事件；类只做资源聚合体，内脏分纯/编排住 `bionic`（实现文件，不跨模块直调）。

```cpp
// ===== bionic.h：对外门面（仿生进程入口装配） =====
namespace bionic {

class Bionic;                                  // 资源聚合体（定义在实现文件）
struct BionicDeleter { void operator()(Bionic*) const; };
using BionicPtr = std::unique_ptr<Bionic, BionicDeleter>;

BionicPtr create(Bio&, Dispatcher&, Timer&, Ipc&, PipeId inbox);  // 装配行为层：登记 on_event 为 inbox 消费者
void      stop(Bionic&);                                         // 停模式 TTL → 注销行为管道 → 释放
void      enter_mode(Bionic&, uint8_t mode);                     // 显式/初始切模式：查 ModeRow.enter → 投 1051 → 按 exit 挂 TTL

}
```

```cpp
// ===== bionic.cc：资源聚合体（实现文件） =====

class Bionic {
public:
    PipeId      inbox;      // 行为管道：610/600/601/602/670（进程内直投）+ 1000/1003（02 投递）+ 1052（04 模板）统一进这
    Dispatcher& d;          // 01：投递走它
    Ipc&        ipc;        // 02：与主进程的联动事件收发（1050/1051 出、1000/1003 入，全 notify）
    Timer&      tmr;        // 04：仅用于模式 TTL（tmr::after / tmr::cancel）
    Bio&        svc;        // 07 本体（同进程）：四操作直调，不见 RPC
    std::vector<BehaviorRow> table;    // 行为决策表（一期常量表）
    std::vector<ModeRow>     modes;    // 模式表
    uint8_t     mode = kModeAwake;
    TimerHandle mode_timer = 0;        // 当前 TTL 句柄（切模式/停机时 cancel）
    uint8_t     timer_mode = 0;        // 该定时器绑定模式（防迟到/旧事件误触发）
    uint32_t    degraded_mask = 0;     // bit(SvcId)：600 kSvcDegraded 置位、kSvcUp 清位；落空 Bio 动作跳过
};
```

```cpp
// ===== bionic.cc：内脏自由函数（实现文件，不跨模块直调） =====
namespace bionic {

// ===== 纯函数：查询/变换，无副作用，可直接单测 =====
const BehaviorRow* lookup_behavior(const Bionic&, const Trigger&);   // 精确优先/通配兜底/首个命中即停
Event  to_event(const BionicSay&, PipeId, uint64_t now_ns);
Event  to_event(const BionicMode&, PipeId, uint64_t now_ns);
Event  to_event(const BionicModeTimer&, PipeId, uint64_t now_ns);

// ===== 编排函数：带副作用，动词用命令式 =====
void on_event(Bionic&, const Event&);            // 行为管道消费者：with(ev, …) 按 type 分流
void on_touch(Bionic&, const TouchPoint&);       // 组 Trigger（source/match/kind/mode_mask）→ 查表 → 执行 then（未命中丢弃计数）
void on_svc_state(Bionic&, const SvcStateInfo&); // 600：维护 degraded_mask（kSvcDegraded 置位 / kSvcUp 清位）
void on_svc_done(Bionic&, const SvcResult&);     // 602：仅完成观测/计数，不对账（seq=0）
void on_dlg_state(Bionic&, const DlgStateInfo&); // 会话状态 → 联动（Trigger: source=kTrigDlgState, match=state）
void on_dlg_cue(Bionic&, const DlgCue&);         // 语义线索 → 行为触发（预留，随语音命令联动落地）
void on_mode_timer(Bionic&, const BionicModeTimer&); // 校验到期模式 → 查 kTrigModeTimer 行（无行回退 exit.next_mode）→ 切模式
void execute(Bionic&, const std::vector<Action>&);   // 顺序执行动作列表（execute_action 的表驱动）
void execute_action(Bionic&, const Action&);         // kActEnterMode / kActBioConfigure / kActBioTrigger / kActSay（降级服务跳过）
void enter_mode(Bionic&, uint8_t);               // 切模式：取消旧 TTL → 查 ModeRow.enter 逐动作下发 → 投 1051 → exit 有值则挂 1052
void request_say(Bionic&, uint8_t reason, std::string text = {});  // 组 kTypeBionicSay → ipc::notify（经中枢转对话进程）
}
```

## 接口与流水线

本模块与外界只有两面：**进程内**（07 四操作直调 + 五类事件 600/601/602/610/670 直投 + 04 TTL 模板事件）+ **进程间**（与主进程 02 notify 四类事件）。仿生进程 `connect` 主进程时 `events` = 行为管道——1000/1003 的 notify 到达即直投；`bio::start` 的 `events` 参数同为行为管道（五类进程内事件全部直投）；行为管道同时收 04 模板 `1052`。

### 事件进出面

| 方向 | 事件 | 号 | 载体 | 消费/产生 |
|---|---|---|---|---|
| 入（进程内） | `kTypeTouch` | 610 | 进程内直投 | `on_touch`：组 Trigger 查行为表 → 执行 `then`（未命中丢弃计数） |
| 入（进程内） | `kTypeSvcState` | 600 | 进程内直投 | `on_svc_state`：维护 `degraded_mask`（降级感知） |
| 入（进程内） | `kTypeSvcDone` | 602 | 进程内直投 | `on_svc_done`：仅完成观测/计数，不对账（`seq=0`） |
| 入（进程内） | `kTypeSvcError` / `kTypeTempReport` | 601 / 670 | 进程内直投 | 忽略（事件面预留；不入决策表、不报错） |
| 入（进程内） | `kTypeBionicModeTimer` | 1052 | 04 `tmr::after` 模板 | `on_mode_timer`：校验到期模式 → 查 `kTrigModeTimer` 行 → 切模式（回普通） |
| 入（02） | `kTypeDlgState` | 1000 | `notify` | `on_dlg_state`：会话状态 → 联动 |
| 入（02） | `kTypeDlgCue` | 1003 | `notify` | `on_dlg_cue`：语义线索 → 行为触发（预留） |
| 出（02） | `kTypeBionicSay` | 1050 | `notify` | 主动说话请求 → 对话进程 biz-dialog（经中枢转发） |
| 出（02） | `kTypeBionicMode` | 1051 | `notify` | 模式广播 → 对话联动/观测（经中枢转发） |

### 模式与限时退出（`ModeRow.enter` + `ModeExit`）

- `enter_mode(m)`：若存在旧 `mode_timer` 先 `tmr::cancel` 并清 0；查 `ModeRow{mode=m}` 的 `enter`，逐个动作执行（`enter` 只放生物配置/触发）；更新 `mode = m`；投 `kTypeBionicMode{1051}`；若 `exit` 有值，用 `tmr::after` 登记 1052（模板负载 `BionicModeTimer{mode=m}`、收件管道 = `inbox`），延迟换算 `delay_ns = uint64_t(exit.ttl_ms) * 1'000'000ULL`（`ModeExit.ttl_ms` → 04 ns 入参，换算点固定在此）；记 `mode_timer` 与 `timer_mode = m`。
- `on_mode_timer(ev)`：先校验 `ev.mode == timer_mode == mode`（不匹配视为迟到/旧定时器直接丢弃）；清 `mode_timer`；查行为表 `Trigger{source=kTrigModeTimer, match=ev.mode, kind=0, mode_mask}`，命中则执行 `then`（通常含 `kActEnterMode(next_mode)`）；若查无行则回退取当前 `ModeRow.exit.next_mode` 直接 `enter_mode`。`kTrigModeTimer` 行允许追加 `kActSay`（如 `kSayRelieved`）。
- 定时语义由 04 提供（时间堆/timerfd 原语，见 [04](./04-timer.md)）；本模块只持这一个句柄，切模式、`stop` 时取消，不做其它定时。行为管道单线程裁决，`mode_timer` 与 `timer_mode` 无并发竞态。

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
    Note over BIZ: 行为表查行（source/part/kind/mode_mask）→ then 动作列表
    BIZ->>A: bio::trigger（kSvcMotion，play，wink_ear，进程内直调）
    A->>D05: txio::command（动作库步序，经主进程转发）
    D05-->>A: kTypeActuatorDone（步序推进）
    A-->>BIZ: kTypeSvcDone（完成观测，不对账，进程内直投）
```

### 惊吓联动（睡觉/安静被摸 → 限时惊吓 → 回普通）

```mermaid
sequenceDiagram
    autonumber
    participant I as biz-bionic 行为管道
    participant S as 07 五服务（同进程）
    participant TM as 04 定时器
    participant D as biz-dialog（对话进程）

    Note over I: 当前 kModeSleep / kModeQuiet
    I->>I: kTypeTouch 610 → 查表命中（part/kind=T Down, mode_mask=Sleep|Quiet）
    I->>S: Action[kActEnterMode kModeScared] → enter_mode
    S->>S: 呼吸 curve=excited、心率 rate=scared、动作 scale=1.2
    I->>D: kTypeBionicMode 1051（mode=kModeScared，经中枢）
    I->>TM: tmr::after(ttl_ms) 登记 kTypeBionicModeTimer 1052（mode=Scared）
    I->>S: Action[kActBioTrigger] kSvcMotion play=scared（动作库）
    I->>D: Action[kActSay] kTypeBionicSay 1050（reason=kSayScared，text 空）
    Note over D: on_bionic_mode：记 bionic_mode=Scared<br/>on_bionic_say：按 reason 查话术表直通 TTS<br/>build_messages 注入受惊风格（文本层）
    TM-->>I: 到期 kTypeBionicModeTimer 1052（mode=Scared）
    I->>I: 校验 timer_mode==mode → 查 kTrigModeTimer 行 → kActEnterMode(Awake)
    I->>S: 应用 Awake enter（curve=calm、rate=calm、target=37.0 等）
    I->>D: kTypeBionicMode 1051（mode=kModeAwake）
    Note over D: bionic_mode=Awake，清风格，后续正常说话
```

- 惊吓模式下再次被摸：行为表配 `mode_mask=Scared` 的行（一期默认不动作/不刷新 TTL；需要刷新则在该行放 `kActEnterMode(kModeScared)`，由 `enter_mode` 重臂定时器）。
- 惊吓期间的部位差异由命中行 `then` 的第一个 `kActBioTrigger`（动作名）与 `kActSay.reason` 决定；动作库/曲线/心率资产名住 07。
- 对话语气只落文本层（`ModeStyleRow` 提示词 + `SayRow` 话术，见 [biz-dialog](./biz-dialog.md)）；声学语速等 TTS 参数扩展记该文优化预留。

### 舒服联动（清醒被摸 → 限时舒服 → 回清醒）

```mermaid
sequenceDiagram
    autonumber
    participant I as biz-bionic 行为管道
    participant S as 07 五服务（同进程）
    participant TM as 04 定时器
    participant D as biz-dialog（对话进程）

    Note over I: 当前 kModeAwake
    I->>I: kTypeTouch 610 → 查表命中（part/kind=T Down, mode_mask=Awake）
    I->>S: Action[kActEnterMode kModeComfort] → enter_mode
    S->>S: 呼吸 curve=calm、心率 rate=calm、动作 scale=1.1
    I->>D: kTypeBionicMode 1051（mode=kModeComfort，经中枢）
    I->>TM: tmr::after(ttl_ms) 登记 kTypeBionicModeTimer 1052（mode=Comfort）
    I->>S: Action[kActBioTrigger] kSvcMotion play=pat（动作库）
    I->>D: Action[kActSay] kTypeBionicSay 1050（reason=kSayHappy，text 空）
    Note over D: on_bionic_mode：记 bionic_mode=Comfort<br/>on_bionic_say：按 reason 查话术表直通 TTS<br/>build_messages 注入舒服风格（文本层）
    TM-->>I: 到期 kTypeBionicModeTimer 1052（mode=Comfort）
    I->>I: 校验 timer_mode==mode → 查 kTrigModeTimer 行 → kActEnterMode(Awake)
    I->>S: 应用 Awake enter（curve=calm、rate=calm、target=37.0 等）
    I->>D: kTypeBionicMode 1051（mode=kModeAwake）
    Note over D: bionic_mode=Awake，清风格，后续正常说话
```

- 舒服模式下再次被摸：行为表配 `mode_mask=Comfort` 的行（一期默认不动作/不刷新 TTL；需要刷新则在该行放 `kActEnterMode(kModeComfort)`，由 `enter_mode` 重臂定时器）。
- 舒服期间的部位差异由命中行 `then` 的第一个 `kActBioTrigger`（动作名）与 `kActSay.reason` 决定；动作库/曲线/心率资产名住 07。
- 舒服模式复用现有 `calm` 曲线/心率与 `pat` 动作（07 现 mock 已具备）；到期回 `kModeAwake`，与惊吓共用同一个模式 TTL 句柄。

### 对话联动（02 事件，双向只 notify）

```mermaid
sequenceDiagram
    autonumber
    participant D as biz-dialog（对话进程）
    participant B as biz-bionic（仿生进程）

    D->>B: kTypeDlgState(1000)（kSpeaking → 压低动作幅度）
    D->>B: kTypeDlgCue(1003)（"跳个舞"命令，预留）
    Note over B: 行为表/模式表查行 → Action 序列（进程内）
    B->>D: kTypeBionicSay(1050)（被吓到，请求说话）
    B->>D: kTypeBionicMode(1051)（切到惊吓/睡觉模式）
    Note over D: on_bionic_say 查话术直通 TTS / on_bionic_mode 注入风格并联动
```

### 例子：装配 + 触摸反射 + 联动

```cpp
// 仿生进程装配（启动时）：07 本体 + 行为层（同进程）
auto svc = bio::create(*d, *timer, *ip);               // 07 本体：五服务装配
auto bb  = bionic::create(*svc, *d, *timer, *ip, 行为管道); // 行为层：登记 on_event 为行为管道消费者
bionic::enter_mode(*bb, kModeAwake);                   // 初始模式：查模式表 enter → 各服务配置/触发

// 触摸反射（进程内）：610 → on_touch → 组 Trigger 查表 → execute(then)（直调，无 RPC）
// 对话联动（02）：1000/1003 投行为管道 → on_dlg_* 查表；
//                request_say(*bb, kSayScared) → ipc::notify（经中枢）→ 对话进程 biz-dialog
```

### 与 01/02/04 的对接

| 来源 | 事件 | biz-bionic 怎么处理 |
|---|---|---|
| 07（进程内） | `kTypeTouch` 610 | `on_touch`：组 `Trigger` 查行为表 → 执行 `then` 动作列表 |
| 07（进程内） | `kTypeSvcState` 600 / `kTypeSvcDone` 602 | `on_svc_state`：维护 `degraded_mask`、降级 Bio 动作跳过；`on_svc_done`：仅观测不对账（`seq=0`） |
| 07（进程内） | `kTypeSvcError` 601 / `kTypeTempReport` 670 | 忽略（预留观测，不入决策表、不报错） |
| 02 | `kTypeIpcNotify`：`kTypeDlgState` 1000 | `on_dlg_state`：组 `Trigger{source=kTrigDlgState, match=state}` 查表 → 执行 |
| 02 | `kTypeIpcNotify`：`kTypeDlgCue` 1003 | `on_dlg_cue`：语义线索 → 行为触发（预留） |
| 04（进程内） | `kTypeBionicModeTimer` 1052 | `on_mode_timer`：校验到期模式 → 查 `TrigModeTimer` 行 → 切模式（`exit.next_mode` 回退） |
| 01 | —（不代跑） | 决策查表是轻量纯逻辑，行为管道线程直跑 |

### 一期数据表示例（部位名/数值待 BOM 定稿，改表不改代码）

模式表（`modes`）：

| mode | enter（只放 Configure/Trigger） | exit |
|---|---|---|
| `kModeAwake` | Configure: Temp target=37.0/0.5；Motion scale=1.0；Trigger: Breath curve=calm、Heart rate=calm | 无 |
| `kModeSleep` | Configure: Temp target=36.5；Motion scale=0.5；Trigger: Breath curve=sleepy、Heart rate=sleepy | 无 |
| `kModeQuiet` | Configure: Motion scale=0.3；Trigger: Breath curve=calm、Heart rate=calm | 无 |
| `kModeScared` | Configure: Motion scale=1.2；Trigger: Breath curve=excited、Heart rate=scared | `{ttl_ms=3000, next_mode=kModeAwake}` |
| `kModeComfort` | Configure: Motion scale=1.1；Trigger: Breath curve=calm、Heart rate=calm | `{ttl_ms=3000, next_mode=kModeAwake}` |

行为表（`table`，摘要；部位 `part` 编号语义归本模块，07 只做 `code→part`）：

| 条件（source / match / kind / mode_mask） | then 动作序列 |
|---|---|
| Touch / part=1（左耳） / Down / Sleep\|Quiet | `EnterMode(Scared)` → `BioTrigger(Motion play=scared)` → `Say(kSayScared)` |
| Touch / part=2（头顶） / Down / Sleep\|Quiet | `EnterMode(Scared)` → `BioTrigger(Motion play=shiver)` → `Say(kSayScared)` |
| Touch / 任意(0) / Down / Awake | `EnterMode(Comfort)` → `BioTrigger(Motion play=pat)` → `Say(kSayHappy)` |
| Touch / 任意(0) / Down / Scared | 空（一期默认不重复惊吓、不刷新 TTL） |
| Touch / 任意(0) / Down / Comfort | 空（一期默认不重复舒服、不刷新 TTL） |
| ModeTimer / match=Scared / 0 / Scared | `EnterMode(Awake)`（可选追加 `Say(kSayRelieved)`） |
| ModeTimer / match=Comfort / 0 / Comfort | `EnterMode(Awake)` |

> 动作库需在 07 侧补 `scared` / `shiver` 等动作行（现 mock 仅 `wink_ear`/`pat`，见 [07](./07-bionic.md)）；`excited` 呼吸曲线与 `scared` 心率行已存在；舒服模式使用的 `calm` 曲线/心率与 `pat` 动作均已存在（mock 可用）。

## 规则

- **每次反射都经行为层决策**：07 不自作主张——本模块未装配/已 stop 时，触摸只上报不动作（一期），兜底反射表见 [07](./07-bionic.md)「优化预留」。
- **与对话只经事件**：入 = 1000/1003、出 = 1050/1051，一律 02 `notify` 单向（无 RPC 往返、无超时行、不共享 `SessionId` 状态——只作负载字段透传）；不直调 biz-dialog 函数，同理对话不直调 `bio::`。
- **表驱动、改表不改代码**：所有"什么时候做什么"由 `BehaviorRow`（条件 + `then` 动作列表）与 `ModeRow`（`enter` + 可选 `exit`）表达；查表命中即停，不写业务 `if` 链；新增行为 = 加行/加动作枚举行。
- **库表归属**：呼吸曲线名/动作名/心率名/部位编号引用自 [07](./07-bionic.md)（按名字，触发消息不带参数细节）；部位语义映射、行为决策表与模式表 = 本模块内政（改表不改代码）。
- **心率归调度**：`kSvcHeart` 的速率由本模块按模式/对话状态选择（`trigger rate`）；瞬时加速由下一次模式/状态事件收回，07 不做自动衰减（服务只执行节律，不藏策略）。
- **号段**：本模块占 1050–1099（`kBiz`）——1050 主动说话 / 1051 模式广播 / 1052 模式 TTL 到期，1053–1099 预留；入站事件号段随主人（1000/1003 在 `dlg.h`、600–670 在 `bio.h`）；新增类型在本节扩展并出行（`EventDef` 声明即注册，见 [../policy.md](../policy.md)）。
- **背压**：1050/1051/1052 全 `kBlock`——联动依据不许丢（低频堵不住也丢不起：漏一次 say = 该说话没说话）。
- **生命周期**：随仿生进程生灭（仿生进程入口调 `bionic::create` 装配、`bionic::stop` 拆卸；07 不装配行为层）；`stop` 先 `tmr::cancel` 模式 TTL 句柄再注销行为管道；模式与两张表是纯数据，进程重启回初始模式（`kModeAwake`），不做原地热迁。
- **线程安全**：行为管道消费**单线程裁决**（决策查表、模式切换、`mode_timer` 重臂/取消、say 组包全在此串行，同 02/03/06 的 inbox 裁决点）；`bio::` 门面任意线程可调（[07](./07-bionic.md) 既有规则）。
- **错误**：不写分支——07 服务降级（600 `kSvcDegraded`）由 `on_svc_state` 记 `degraded_mask`，查表照旧、命中降级服务的 Bio 动作在 `execute_action` 跳过不重试；行为层不持 pending 账本、`SvcReq.seq = 0` 不对账；不新增错误源行（错误归属见 [../policy.md](../policy.md)）。
- **优化预留**：兜底反射表（本模块不在场时 07 按表本地反射）；语音命令直通（1003 → 动作/模式的命令行表）；手势识别（多点触控归一化产物，1053+ 出行）；`Action` 内联文本/多话术 reason 扩展。
