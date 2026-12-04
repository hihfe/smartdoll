# 01 事件后端：io_uring → epoll 回退设计

> 状态：设计 v0.1 · 2026-12-04
> 关联：[plan-epoll-backend.md](./plans/plan-epoll-backend.md)、[modules/01-dispatcher.md](./modules/01-dispatcher.md)、[with.md](./with.md)
> 目标板：i.MX6ULL（Linux 4.19，io_uring 不可用）

---

## 0. 一句话

把 01 里的 io_uring 薄壳抽成 **`Reactor` 内部接口**，新增 **epoll 实现**；同一套 `disp` 门面在「内核 ≥5.1」和「老内核（4.19）」上都能跑，**业务模块零改动**。

---

## 1. 背景

| 事实 | 影响 |
|---|---|
| 板子内核 4.19 无 io_uring（`syscall(425)` = `ENOSYS`） | `io_uring_queue_init` 失败，`Ring` 不可用 |
| 每个子进程都自带 `01 + 02 + 04` | 5 个可执行文件没有一个能启动 |
| io_uring 只在 `disp.cc` 用了 4 组 API | 回退面小，可以只动 01 |
| 上层 02/03/04/05/06/biz 只调 `disp` 门面 | 契约与业务无需改 |

io_uring 的实际用法只有：

```text
io_uring_queue_init                    建环
get_sqe + prep_read/prep_write + data  挂一次读/写
for_each_cqe + cq_advance              收完成项
submit_and_wait(1)                     阻塞等至少一个完成
```

没有 accept/connect/sendmsg 等 opcode，全部是 **fd 上的读/写**。

---

## 2. 目标与非目标

### 目标

1. x64 开发机继续走 io_uring，行为不变。
2. 老内核走 epoll，同一份源码、同一套门面。
3. 运行时自动选择，失败可回退；测试可强制指定。
4. 完成项、错误码、取消/迟到、`stop` 语义在两个后端上保持一致。
5. 上层业务模块、`disp.h` 门面语义不变。

### 非目标

- 不改 01 以上契约与业务模块。
- 不做 poll/select 等第三个后端。
- 不做 io_uring 高级特性（multishot、fixed files、registered buffers）。
- 不解决 C++23 工具链（交叉编译见 [plan-epoll-backend.md](./plans/plan-epoll-backend.md) P5）。
- 不重构管道、线程池、背压。

---

## 3. 总体结构

```text
disp.cc（编排层）
  ├─ 账本 OpTable：ticket / settle / rearm（不动）
  ├─ 翻译 translate：Completion → Event（不动）
  ├─ 管道 / 线程池 / 背压（不动）
  └─ Reactor 内部接口（disp_backend.h）
       ├─ disp_uring.cc   io_uring 实现（DOLL_HAS_URING 时编入）
       └─ disp_epoll.cc   epoll 实现（恒编入）
```

要点：

- **库类型不出 TU**：`disp.cc` 不再 `#include <liburing.h>` 或 `<sys/epoll.h>`。
- 后端只负责「挂单 / 等完成 / 关闭收口」，不碰账本与事件翻译。
- `Reactor` 是**模块内脏**，只出现在 `src/01-dispatcher/`，不进 `disp.h`。

---

## 4. 内部契约

```cpp
namespace disp::detail {

struct Completion {
    int64_t res;          // ≥0 = 字节数；<0 = -errno
    OpCtx*  op;           // 票根：账本条目指针（稳定地址）
    bool    silent = false;  // 关闭收口专用：只结账，不翻事件
};

class Reactor {
public:
    virtual bool   arm(OpCtx&) = 0;                        // 挂一张申请单（仅循环线程）
    virtual size_t wait(std::vector<Completion>&) = 0;     // 阻塞到 ≥1 完成
    virtual size_t cancel_fd(int fd, std::vector<Completion>&);  // 关闭前收口
    virtual const char* name() const = 0;
};

std::unique_ptr<Reactor> make_uring();   // 不可用返回 nullptr
std::unique_ptr<Reactor> make_epoll();
}
```

### 4.1 约定

| 约定 | 说明 |
|---|---|
| 调用线程 | `arm` / `wait` / `cancel_fd` **只在循环线程**调用 |
| `res` | 对标 io_uring `cqe.res`：成功为字节数，失败为 `-errno` |
| `arm` 失败 | 返回 `false`（SQ 满 / fd 非法 / 同方向重复），由 `disp.cc` 抛错 |
| `silent` | 关闭收口：只做 `settle`，不 `translate`、不投事件 |
| `cancel_fd` | 只在 epoll 有意义；uring 保持空实现（关闭由内核完成项收口） |

---

## 5. 后端选择

```cpp
DispatcherPtr create() {
    const char* forced = getenv("DOLL_DISP_BACKEND");   // "uring" | "epoll" | 未设
    // epoll → make_epoll()
    // uring → make_uring()
    // 未设 → make_uring() 失败再 make_epoll()
    // 两者都失败 → 抛 runtime_error
}
```

| 场景 | 行为 |
|---|---|
| x64 开发机 | 默认 io_uring |
| i.MX6ULL（4.19） | 自动回退 epoll |
| 测试 | `DOLL_DISP_BACKEND=epoll` 强制同一条路径 |
| 无 liburing 构建 | `make_uring()` 返回空，直接 epoll |

构建开关（CMake）：

```cmake
add_library(disp STATIC disp.cc disp_epoll.cc)
if(URING_LIB)
    target_sources(disp PRIVATE disp_uring.cc)
    target_compile_definitions(disp PRIVATE DOLL_HAS_URING=1)
endif()
```

---

## 6. io_uring 后端

只是把原来的 `Ring` 平移到 `disp_uring.cc`：

| 方法 | 实现 |
|---|---|
| `arm` | `get_sqe` → `prep_read/prep_write`（`kSocketWrite` 走写，其余走读）→ `sqe_set_data64(&op)` |
| `wait` | `submit_and_wait(1)`（`EINTR` 重试）→ `for_each_cqe` → `cq_advance` |
| `cancel_fd` | 空实现，保持现状 |

语义与改造前逐字节一致。

---

## 7. epoll 后端

### 7.1 状态

```cpp
struct Pending { OpCtx* op = nullptr; size_t off = 0; };
struct Slot    { Pending rd, wr; bool added = false; };

std::unordered_map<int, Slot> slots_;   // fd → 全双工在飞单
int epfd_;                              // epoll_create1(EPOLL_CLOEXEC)
```

- **同 fd 读/写两个槽**：支持 socket 全双工。
- **每槽一张在飞单**：上层保证「每对端/连接/设备一张」。
- `off`：写偏移，跨 `EAGAIN` 续写用。

### 7.2 `arm`

```text
fd 非法            → false
fcntl 设 O_NONBLOCK
取 rd 或 wr 槽；该槽已有 op → false
绑定 op、off = 0
sync_fd：按 pending 计算 interest
```

**为什么强制非阻塞**：epoll 只通知「就绪」，真正的 `read/write` 由本层执行；阻塞 fd 会卡死整个事件循环。

### 7.3 interest mask

```text
mask = (rd.op ? EPOLLIN : 0) | (wr.op ? EPOLLOUT : 0)

mask == 0 → EPOLL_CTL_DEL + 从表里删除
mask != 0 → 首次 ADD，之后 MOD
```

使用 **level-triggered**：简单、可靠；但必须**按 pending 精确增删**，否则没有在飞单的方向会一直就绪、空转 100% CPU。

### 7.4 `wait`

```text
epoll_wait(-1)（EINTR 重试）
对每个就绪 fd：
   有读单且 (IN|HUP|ERR) → serve_read
   有写单且 (OUT|HUP|ERR) → serve_write
   sync_fd（可能有槽清空 → DEL）
```

### 7.5 读

```text
read(fd, buf, len) 一次
  rc >= 0        → 完成 { rc, op }（rc = 0 即 EOF，上层按断连处理）
  rc < 0 EINTR   → 保留 pending，下轮再试
  rc < 0 EAGAIN  → 保留 pending，下轮再试
  rc < 0 其它    → 完成 { -errno, op } → 上层翻 kTypeError
```

### 7.6 写：写满才报完成

```text
while (off < len):
    write(fd, buf+off, len-off)
      > 0           → off += rc，continue
      EINTR         → continue
      EAGAIN        → 保留 pending + off，等下次 EPOLLOUT
      < 0 其它      → 完成 { -errno, op }
完成 { off, op }
```

**原因**：上层 `ipc::on_write_done` 把完成项当成「整帧写完」并释放缓冲；如果 epoll 只写一部分就报完成，会丢帧。io_uring 的短写也有同样隐患，所以这条同时是既有缺陷的兜底。

### 7.7 EOF / ERR / HUP

- 读返回 0 → `Completion{0}` → `kTypeIoReadDone` 且 `bytes=0` → 上层关连接。
- `EPOLLERR` / `EPOLLHUP` 也尝试一次 `read` / `write`，用系统调用结果决定完成码。
- 不使用 `EPOLLRDHUP`（依赖 `_GNU_SOURCE`，`EPOLLHUP` 已覆盖）。

---

## 8. fd 生命周期与 `cancel_fd`

### 8.1 问题

io_uring 下 `close(fd)` 后，在飞读单通常还能收到一个完成项；**epoll 下 fd 一关，事件永远不来了**：

- 账本 `OpTable` 里的条目不会被 `settle`，泄漏；
- 上层也收不到断连事件。

### 8.2 协议

```text
业务关闭 fd 之前：
    disp::cancel_fd(d, fd)
        ├─ 循环线程：cancel_now
        └─ 其它线程：post(kTypeCancelFd, fd) → 循环线程 cancel_now
    backend.cancel_fd(fd)
        → EPOLL_CTL_DEL
        → 为 rd/wr 在飞单合成 { -EBADF, op, silent = true }
    handle_completion
        → settle（只结账，不 translate、不投事件）
业务再 close(fd)
```

`silent` 的原因：关闭方（如 `ipc::close_peer`）已经按业务语义上报了 `kTypeIpcBroken`；如果完成项再翻一次 `kTypeError`，会出现重复断连事件。

### 8.3 调用点（P3 落地）

| 位置 | 说明 |
|---|---|
| `ipc.cc close_peer` | 关闭对端连接 fd |
| `ipc.cc stop` | 收尾关闭 peer |
| `net.cc client_close` | 关闭网络连接 |
| `tmr.cc` 析构 | 关闭 timerfd |

> io_uring 后端 `cancel_fd` 为空实现，保持现行为；epoll 后端必须接。

---

## 9. 两个后端的语义对照

| 语义 | io_uring | epoll | 处理 |
|---|---|---|---|
| 建后端 | `io_uring_queue_init` | `epoll_create1` | 失败回退 |
| 挂单 | SQE | 记录 pending + `epoll_ctl` | 同为一次读/写 |
| 等待 | `submit_and_wait(1)` | `epoll_wait(-1)` | 都阻塞到 ≥1 |
| 完成码 | `cqe.res` | 自己 syscall 的返回值 | 统一 `res≥0 / -errno` |
| EOF | `res=0` | `read=0` | 一致 |
| 错误 | `res=-errno` | `-errno` | 一致 |
| 短写 | 内核可能短写 | 写满再完成 | epoll 更严格；ipc 仍需修 |
| fd 关闭 | 内核完成项 | 无事件 | `cancel_fd` 收口 |
| 取消/迟到 | `cancelled` 单照常完成 → settle 拒绝计数 | 同左（照常 arm） | 语义一致 |
| 普通文件 | 支持 | 不支持 | 当前无使用；后续禁止走 01 |

---

## 10. 线程模型

```text
循环线程：run() → reactor.wait() → handle_completion → dispatch_to_pipes
其它线程：post() / submit_op() / cancel_fd() 一律投队列，由循环线程代交
线程池：drain_pipe() 消费业务事件，结果再 post() 回流
```

- `arm` / `wait` / `cancel_fd` 的**后端状态只在循环线程访问**。
- `stop()`：`running=false` + 写 `wake_fd`；循环收到内部唤醒完成项后退出，再 drain 队列。
- 内部唤醒（`kInternalWakeSource`）仍走「eventfd 读单 + 重挂」，两个后端一致。

---

## 11. 不变量

1. 同一 fd 同一方向最多一张在飞单（上层保证）。
2. 同一 fd 的读、写可并存（全双工）。
3. `arm` 完成后，上层不得释放 `OpCtx.buf`，直到收到该单完成项。
4. `cancelled` 申请单仍要 `arm`，完成时由 `settle` 拒绝并计入 `late_drops`。
5. fd 必须是 epoll 可管理的类型（socket / pipe / eventfd / timerfd / evdev）；普通文件禁止。
6. 关闭 fd 前必须 `disp::cancel_fd`（epoll 后端）。
7. `silent` 完成项不产生事件，只结账。

---

## 12. 测试策略

### 12.1 双后端跑法

```bash
ctest --test-dir build -j                 # 默认 io_uring
DOLL_DISP_BACKEND=epoll ctest --test-dir build -j
```

或在 `tests/CMakeLists.txt` 给机制测试加 `ENVIRONMENT`，同一二进制跑两遍。

### 12.2 用例矩阵

| 用例 | 验证点 |
|---|---|
| eventfd 唤醒（现有） | 内部唤醒、`kTypeWake` |
| timerfd 到期（现有） | `kTypeTimeout`、过期计数 |
| 作废单迟到（现有） | `settle` 拒绝、`late_drops` |
| EOF | `read=0` → 读完成 bytes=0 |
| 短写/大帧 | 写满才完成、不丢帧 |
| fd 关闭带在飞单 | `cancel_fd` 收口、不泄漏、不重复事件 |
| 同 fd 全双工 | 读、写两槽互不覆盖 |
| 多 fd | interest mask 正确 |
| stop | 唤醒、drain、门面拒绝 |
| 管道顺序（现有） | 单 fd 单读单写仍保序 |

---

## 13. 风险与取舍

| 风险 | 说明 | 取舍 |
|---|---|---|
| 阻塞 fd | epoll 下会卡死循环 | 后端 `arm` 时统一 `O_NONBLOCK`；调用点也显式设置 |
| 普通文件 | epoll 不支持 | 当前无；未来 05 若把 WAV 走 01 需改线程池 |
| 关闭竞态 | `cancel_fd` 与完成项可能交错 | cancel 只在循环线程执行；完成项先收割再处理代交 |
| level-trigger 空转 | interest 不精确会 100% CPU | `sync_fd` 按 pending 增删 |
| 完成顺序 | epoll 批顺序与 io_uring 不同 | 单 fd 单读单写仍保序；不承诺跨 fd 顺序 |
| 短写 | 上层按整帧释放缓冲 | epoll 写满才完成；ipc 补 offset |

---

## 14. 实施状态

| 阶段 | 状态 |
|---|---|
| 设计文档 | ✅ 本文 |
| 计划表 | ✅ [plan-epoll-backend.md](./plans/plan-epoll-backend.md) |
| P1 后端抽象 | ⬜ 待实现 |
| P2 epoll 后端 | ⬜ 待实现 |
| P3 fd 生命周期 | ⬜ 待实现（`cancel_fd` 调用点） |
| P4 双后端回归 | ⬜ |
| P5 交叉编译 | ⬜ |
| P6 上板冒烟 | ⬜ |

> 本轮只保留文档：代码草稿未提交、已按约定回退，工作区仅 `doc/` 改动。实现从计划表 P1 开始，验收口径见 §12 与 [plan-epoll-backend.md](./plans/plan-epoll-backend.md)。
