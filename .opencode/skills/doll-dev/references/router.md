# 读取路由

只读命中的行，不全量通读。需求涉及多个模块时取并集，仍按行读。

| 需求涉及 | 只读文档 | 只读代码 |
|---|---|---|
| 事件 / 分发 / 管道 | `doc/modules/01-dispatcher.md` | `include/disp.h`、`src/01-dispatcher/` |
| IPC / RPC / 共享内存 | `doc/modules/02-ipc.md`、`doc/media.md` | `include/ipc.h`、`src/02-ipc/` |
| 网络 / LLM 文本流 / 重连 | `doc/modules/03-network.md`、`doc/policy.md` | 按文档新建 `src/03-network/` |
| 定时 / 超时 / 退避 | `doc/modules/04-timer.md`、`doc/policy.md` | `include/tmr.h`、`src/04-timer/` |
| 设备 IO / 音频 / 触摸 | `doc/modules/05-device-io.md`、`doc/media.md` | `include/dev.h`、`include/stio.h`、`src/05-device-io/` |
| AI / ASR / TTS / LLM | `doc/modules/06-ai.md`、`doc/media.md` | `include/ai.h`、`src/06-ai/` |
| 对话 / 仿生业务 | `doc/modules/biz-dialog.md`、`doc/modules/biz-bionic.md` | 按文档新建 `src/biz-dialog/`、`src/biz-bionic/` |
| 事件号 / 策略 / 切面 | `doc/policy.md`、`doc/with.md` | `include/policy.h`、`include/with.h` |
| 测试 / 构建 | `doc/testing.md` | `tests/CMakeLists.txt`、`tests/common/`、`tests/unit/`、`tests/mech/` |

## 未命中

1. 先读 `doc/Architecture.md` 定位模块，再回本表取行。
2. 仍需扩读时，在证据表写理由：读哪个文件、证明哪条需求。
3. 表里标「按文档新建」的模块尚未落地，按 `doc/modules/` 契约新建，不改 `doc/`。

## 证据表格式

| 需求点 | 文档位置 | 代码位置 | 结论 / 假设 |
| --- | --- | --- | --- |
| 一句话可验收的需求 | 行号或小节 | `file:line` | 已确认 / 假设（写依据） |

- 每行一个需求点，不合并。
- 只写真实存在的路径与行号；假设项标「假设」并写依据。
- step 2 的计划与 step 8 的报告都引用这张表，不重新取证。
