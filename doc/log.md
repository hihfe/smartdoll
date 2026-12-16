# 关键信息日志（DOLL_LOG_FILE）

> 目标：出问题时有一个文件可查——错误收口、断连、重连、超时、任务失败都有痕，而不是只有 stderr 上一行提示或 silent 计数。与 [timing.md](./timing.md) 的 `DOLL_TRACE` 平行：**trace 管耗时，log 管事实**，两个开关各管各的。

## 开关

```bash
DOLL_LOG_FILE=/tmp/doll.log ./build/tools/doll-hub \
  --in data/hello.wav --out out/reply.wav \
  --engine mock --turns 1 --once --timeout 30
```

- **未设 `DOLL_LOG_FILE`（或设为空）时零输出、零行为变化**：不建文件、不写一行，现有测试与 e2e 断言完全不受影响。
- 只写日志文件，不改协议、不改数据面、不参与业务分支；文件打开失败静默降级为零输出。
- 各进程（hub / ai / net / stio / dialog）独立 `O_APPEND` 打开同一文件，每个日志点**一次 `write()` 写一整行**——行不撕裂，跨进程可直接按时间戳合并。
- 环境变量由 hub 经 `posix_spawn` 的原环境继承给子进程，无需额外传参。

## 行格式

```text
[log] <monotonic_s> <pid> <who> <what> <detail>
```

```text
[log] 88954.155s 40211 ipc peer_close peer=3 why=-2
[log] 88956.555s 40213 net reconnect conn=1 step=0 delay_ms=200.0
[log] 88959.058s 40214 dlg turn_archived turn=0 status=0 heard=32 reply=18
[log] 88959.112s 40210 hub exit code=0
```

- `monotonic_s`：来自 `CLOCK_MONOTONIC`（`steady_clock`），与 `[trace]` 行同轴，多进程日志按时间戳合并即可还原先后。
- `pid`：区分写同一文件的多个进程。
- `who`：组件（`ipc` / `net` / `tmr` / `ai` / `dlg` / `hub` / `with`）。
- `what`：关键事件（`peer_close` / `reconnect` / `fire` / `error` / `turn_archived` / `exit` / `settle_late` / `backpressure_drop` / `ticket_fail` / `spawn_fail`）。
- `detail`：键值明细，格式随事件而定（见下表）。

## 接入点

### 切面内嵌（`with.h`，调用点零改动）

| 切面 | `what` | `detail` | 触发 |
|---|---|---|---|
| `settle` 拒绝路 | `settle_late` | `kind=<OpKind>` | 查表落空 / 作废 = 迟到 |
| `backpressure` 拒绝 | `backpressure_drop` | `type=<EventType> qos=<Qos>` | 队列过水位丢弃 |
| `ticket` 失败收口 | `ticket_fail` | `kind=<OpKind>` | 本体抛异常，销账撤超时 |
| `intercept`（待落地） | `error` | `source=<ErrSource> action=<ErrAction>` | 错误拦截落地时带上 |

日志语义只写在切面定义处一次（守住 with 的「注释单点」原则）；上下文全部取自切面 state 里的策略行指针，不新增工厂参数。

### 直接打点（不经过切面的错误收口 / 状态跃迁）

| 组件 | `what` | `detail` | 位置 |
|---|---|---|---|
| `ipc` | `peer_close` | `peer=<PeerId> why=<IpcError>` | `close_peer`（帧头非法 / EOF / 传输错误共用） |
| `net` | `reconnect` | `conn=<ConnId> step=<退避档> delay_ms=<间隔>` | `schedule_reconnect_locked` |
| `tmr` | `fire` | `handle=<TimerHandle> type=<EventType> due_ns=<到期时刻>` | `fire_one` 一次性到期 |
| `ai` | `error` | `task=<TaskId> err=<AiErr> what=<简述>` | `deliver` / `post_failure`（AiErr 收口） |
| `dlg` | `turn_archived` | `turn=<序号> status=<DlgErr> heard=<字节> reply=<字节>` | `archive_turn` |
| `hub` | `spawn_fail` | `bin=<路径> rc=<errno>` | 子进程拉起失败 |
| `hub` | `exit` | `code=<退出码>`（超时另带 `timeout_s`） | 整链收尾 |

**刻意不做**：不给每个 `expected` 落空点都打日志（会把文件淹掉），只记错误被吞咽 / 状态跃迁的收口处；不做日志级别、轮转、异步写（当前规模用不上，YAGNI）。

## 读法

- **为什么没反应**：先看 `peer_close` / `ticket_fail` / `error`——错误现在会落一行，不再是只加计数。
- **重连是否在跑**：看 `net reconnect` 的 `step` 是否递增、`delay_ms` 是否走到最大档。
- **一句话为什么消失**：看 `dlg turn_archived` 的 `status`（0 = 正常，负值为 `DlgErr`）。
- **进程为何异常退出**：看 `hub exit` 的 `code` 与 `spawn_fail`。

## 实现位置

| 位置 | 内容 |
|---|---|
| `include/log.h` | `DOLL_LOG_FILE` 开关、`O_APPEND` 文件、行格式（单次 `write`）、`mark` / `markf` |
| `include/with.h` | `settle` / `backpressure` / `ticket` 拒绝与失败收口打点 |
| `src/02-ipc/ipc.cc` | `close_peer` 断连 |
| `src/03-net/net.cc` | 重连调度 |
| `src/04-timer/tmr.cc` | 一次性到期 |
| `src/06-ai/ai.cc`、`ai_client.cc` | `AiErr` 收口 |
| `src/biz-dialog/dlg.cc` | 轮次归档 |
| `tools/apps/hub_main.cc` | 子进程拉起失败、整链退出码 |
| `tests/unit/test_log.cc` | 开关、行格式、追加不撕裂 |
| `tests/e2e/dialog_mock.sh` | 打开日志文件并断言至少两个不同 pid 同文件可见 |
