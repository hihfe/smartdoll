# 01 事件后端（Proactor）

> 状态：设计 v0.3 · 2026-12-05
> 关联：[plans/plan-epoll-backend.md](./plans/plan-epoll-backend.md)、[modules/01-dispatcher.md](./modules/01-dispatcher.md)、[with.md](./with.md)
> 背景：目标板内核 4.19 无 io_uring，01 需要在同一门面下提供 epoll 后端。回退的动机、范围、排期与验收见计划文档；本文只写结构、契约与不变量，**具体操作步骤住计划文档 §9**。

---

## 职责

1. **定义内部接口**：挂单（`arm`）、等完成（`wait`）、关闭收口（`cancel_fd`）。
2. **提供两个实现**：`io_uring`（默认，内核 ≥5.1）与 `epoll`（老内核）。
3. **隔离库类型**：liburing / epoll 的句柄、SQE/CQE、epoll_event 不出各自翻译单元；`disp.cc` 只见 `Proactor`。
4. **完成项归一**：`res ≥ 0` = 字节数，`res < 0` = `-errno`；关闭收口用 `silent` 标记。

**不负责**：账本（ticket / settle）、事件翻译、管道 / 线程池 / 背压（全部留 `disp.cc`）、业务语义。

---

## 数据结构

### 内部契约（`disp_proactor_interface.h`）

```cpp
namespace disp::detail {

struct Completion {
    int64_t res;              // ≥0 = 字节数；<0 = -errno
    OpCtx*  op;               // 票根：指向 OpTable 内条目（地址稳定）
    bool    silent = false;   // 关闭收口：只结账，不翻事件
};

class Proactor {
public:
    virtual ~Proactor() = default;
    virtual bool   arm(OpCtx& op) = 0;                       // 挂一张申请单
    virtual size_t wait(std::vector<Completion>& out) = 0;   // 阻塞到 ≥1 完成
    virtual size_t cancel_fd(int fd, std::vector<Completion>& out);  // 关闭前收口
    virtual const char* name() const = 0;
};

std::unique_ptr<Proactor> make_uring();   // 不可用返回 nullptr
std::unique_ptr<Proactor> make_epoll();

}  // namespace disp::detail
```

**命名口径**：接口是 Proactor（提交操作 → 收完成项）；`io_uring` 为原生 Proactor，`epoll` 用 Reactor 的就绪机制适配出同一套完成项契约（读写在后端 `wait` 内完成）。`EpollReactor` 类名保留，如实反映其内部机制。

| 字段 / 方法 | 语义 |
|---|---|
| `Completion.res` | 对齐 io_uring `cqe.res`：成功字节数、失败 `-errno` |
| `Completion.op` | 账本条目指针；**后端不拥有**，生命周期归 `OpTable` |
| `Completion.silent` | `true` 时只 `settle`，不 `translate`、不投事件 |
| `arm` | 前置：`op.fd` 有效、同 fd 同方向无在飞单；后置：后端持有该单并注册 interest |
| `wait` | 阻塞到至少一个完成，追加到 `out`，返回本批数量 |
| `cancel_fd` | 后置：fd 移出 interest，在飞单生成 `silent` 完成项 |

### 资源聚合体

```cpp
class Dispatcher {
public:
    std::unique_ptr<disp::detail::Proactor> proactor;  // 出生时选定；仅循环线程访问
    // 以下与后端无关，结构见 modules/01-dispatcher.md
    MpmcQueue queue;
    ThreadPool pool;
    OpTable ops;
    int wake_fd = -1;
    uint64_t wake_buf = 0;
    OpCtx wake_op;
    // ...
};
```

| 后端 | 生命周期 | 选择条件 |
|---|---|---|
| `UringProactor` | `io_uring_queue_init` → `io_uring_queue_exit` | 默认；`DOLL_DISP_BACKEND=uring` 可强制 |
| `EpollReactor` | `epoll_create1` → `close(epfd_)` | uring 不可用；`DOLL_DISP_BACKEND=epoll` 可强制 |

### io_uring 后端

```cpp
class UringProactor final : public Proactor {
    io_uring ring_{};
    bool ok_ = false;
};
```

| 数据 | 落点 |
|---|---|
| 在飞单身份 | `io_uring_sqe_set_data64(sqe, uint64_t(&op))` → `cqe.user_data` |
| 完成项 | `Completion{int64_t(cqe->res), reinterpret_cast<OpCtx*>(cqe->user_data)}` |
| 关闭收口 | 空实现；关闭由内核完成项收口 |

### epoll 后端

```cpp
struct Pending {
    OpCtx* op = nullptr;   // 该方向在飞单；空 = 无
    size_t off = 0;        // 写偏移：跨 EAGAIN 续写用
};

struct Slot {
    Pending rd;            // 读方向
    Pending wr;            // 写方向（同 fd 全双工）
    bool    added = false; // 是否已 EPOLL_CTL_ADD
};

class EpollReactor final : public Proactor {
    int epfd_ = -1;
    std::unordered_map<int, Slot> slots_;   // fd → 全双工在飞单
};
```

| 数据 | 语义 |
|---|---|
| `slots_` | 键 = fd；值 = 该 fd 的读/写两张在飞单 |
| `Slot.rd` / `Slot.wr` | 每方向至多一张；空 = 该方向无在飞单 |
| `Pending.off` | 写进度；`EAGAIN` 时保留，写完才清零 |
| `Slot.added` | 区分 `EPOLL_CTL_ADD` 与 `EPOLL_CTL_MOD` |

#### interest mask 状态表

| `rd.op` | `wr.op` | 注册事件 |
|---|---|---|
| 空 | 空 | 不注册：`EPOLL_CTL_DEL` + 从 `slots_` 删除 |
| 有 | 空 | `EPOLLIN` |
| 空 | 有 | `EPOLLOUT` |
| 有 | 有 | `EPOLLIN \| EPOLLOUT` |

> 无在飞单的方向不注册兴趣，是 level-triggered 下防空转的结构保证。

### 完成项流转

```text
Proactor::wait
   └─ vector<Completion>
        └─ handle_completion
             ├─ silent=true  → settle（只结账）
             └─ silent=false → settle + translate → Event → enqueue_event
```

| 场景 | `res` | `silent` | 上层结果 |
|---|---|---|---|
| 读完成 | 字节数（0 = EOF） | false | `kTypeIoReadDone` |
| 写完成 | 已写字节数（= 整单长度） | false | `kTypeIoWriteDone` |
| 系统调用错误 | `-errno` | false | `kTypeError` |
| 关闭收口 | `-EBADF` | true | 无事件，账本销档 |

---

## 接口与流水线

### 后端选择

```text
DOLL_DISP_BACKEND=epoll → make_epoll()
DOLL_DISP_BACKEND=uring → make_uring()
未设置                 → make_uring() 失败再 make_epoll()
两者皆空               → 抛 runtime_error
```

### 查询面

`proactor->name()` 只用于诊断与日志，不参与业务分支。

### 与 `disp.cc` 的边界

| `disp.cc` 负责 | 后端负责 |
|---|---|
| `ticket` 登记 / `settle` 结案 | 持有 `OpCtx*` 直到完成 |
| `translate` 完成项 → `Event` | 只给 `res` / `silent` |
| 管道投递、线程池、背压 | 不接触 `Event` / `Pipe` |
| 后端选择与生命周期；迟到上环（fd 已关）的静默收口 | 建/销毁自身句柄 |

### 线程模型

```text
循环线程：run() → proactor.wait() → handle_completion → dispatch_to_pipes
其它线程：post() / submit_op() / cancel_fd() 一律投队列，由循环线程代交
线程池  ：drain_pipe() 消费事件，结果再 post() 回流
```

| 方法 | 调用线程 |
|---|---|
| `arm` | 仅循环线程 |
| `wait` | 仅循环线程 |
| `cancel_fd` | 仅循环线程（外部经 `disp::cancel_fd` 代交） |

### 关闭收口的数据关系

```text
OpTable（拥有 OpCtx）
   ▲ find/erase by OpCtx*
   │
EpollReactor.slots_[fd].rd/wr.op ── cancel_fd ──→ Completion{-EBADF, op, silent=true}
   │
   └─ 关闭前必须先移出 interest，再 close(fd)
```

`disp::cancel_fd(d, fd)` 可从任意线程调用：循环线程直接执行；其它线程 `post(kTypeCancelFd)` 代交。

---

## 规则

1. **方向唯一**：同一 fd 同一方向至多一张在飞单；读、写两个方向可并存。
2. **缓冲寿命**：`arm` 成功后，上层不得释放 `OpCtx.buf`，直到收到该单完成项。
3. **取消语义**：`OpCtx.cancelled` 的单仍要 `arm`；完成时由 `settle` 拒绝并计入 `late_drops`。
4. **fd 类型**：必须是 epoll 可管理的对象（socket / pipe / eventfd / timerfd / evdev）；普通文件禁止走本层。
5. **关闭纪律**：关闭 fd 前必须 `disp::cancel_fd`，否则 epoll 下在飞单永远收不到完成。
6. **静默收口**：`silent` 完成项只结账、不投事件，避免重复断连上报。
7. **所有权**：`OpCtx` 由 `OpTable` 拥有，`Proactor` 只借指针；后端不负责登记/销档。
8. **非阻塞**：epoll 后端在 `arm` 时保证 fd 非阻塞，避免事件循环被单次 `read/write` 卡住。

---

## 实施状态

| 阶段 | 状态 |
|---|---|
| 设计文档 | ✅ 本文（v0.3） |
| 计划与操作细则 | ✅ [plans/plan-epoll-backend.md](./plans/plan-epoll-backend.md) §9 |
| 代码 | 🟢 P1~P4 已落地：`Proactor` 接口 + io_uring/epoll 双后端（A.1~A.6）+ 关闭收口/非阻塞/短写续写；ctest 双后端 **424/424** 全绿（base 381 + epoll 整跑 38 + e2e 双跑）；稳定性 20×/例、ASan 另验 |
