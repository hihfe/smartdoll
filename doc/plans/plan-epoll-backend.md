# 01 事件后端 epoll 回退落地计划（i.MX6ULL · 内核 4.19 · 业务零改动）

> 状态：草案 v0.1 · 2026-12-04
> 设计：[../epoll-backend.md](../epoll-backend.md)（结构 / 契约 / 不变量）；操作细则见本文 §9
> 基线：`main@0b055bd`，`ctest --test-dir build` **370/370** 通过
> 目标板：EmbedFire i.MX6ULL（Debian 10，Linux `4.19.35-imx6`，armv7l，glibc 2.28，486MB DDR3）
> 约束：**不升级内核**；不改 01 以上契约与业务模块；x64 开发机继续走 io_uring
> 估算：**约 7.5 人日**（范围 6.5~8.5，不含等待/返工）

---

## 0. 摘要

1. **阻塞点只有一个**：板子内核 4.19 没有 io_uring（实测 `syscall(425)` 返回 `ENOSYS`），而 `src/01-dispatcher/disp.cc` 的 `Ring` 强依赖它；每个子进程都自带 01，所以 **5 个可执行文件一个都起不来**。
2. **改动面很小**：io_uring 只在 01 用了 4 组 API（建环、取 SQE + prep read/write、收 CQE、submit_and_wait），上层 02/03/04/05/06/biz **只调 `disp` 门面**，不碰 liburing。因此回退**只动 01 + 构建 + 少量 fd 生命周期修正**。
3. **做法**：把 `Ring` 抽成内部 `Proactor` 后端接口，提供 `io_uring` 与 `epoll` 两个实现；运行时先试 uring、失败退 epoll；x64 默认 uring，板子走 epoll。
4. **最大风险不在 epoll 本身**，而在两处语义差：**fd 关闭时在飞申请单的收口**、**阻塞 fd + 短写**。本计划把它们单列为 P3。
5. 本计划**不含**换内核（另立备选轨道，见 §6），也**不含** C++23 工具链本身（见 §3 P5）。

---

## 1. 已定决策

| # | 决策点 | 选择 | 依据 | 代价 | 影响面 |
|---|---|---|---|---|---|
| D1 | 后端形态 | 抽 `Proactor` 内部接口，uring / epoll 两实现 | 业务只依赖门面，库里类型不出 01 | 多 2 个 TU | `src/01-dispatcher/` |
| D2 | 选择时机 | **运行时自动**：先 `io_uring_queue_init`，失败退 epoll；支持 `DOLL_DISP_BACKEND=uring\|epoll` 强制 | 一份二进制两端都能跑，测试可强制 | 两条路径都要测 | `disp::create()` |
| D3 | 编译策略 | `DOLL_EVENT_BACKEND=auto\|uring\|epoll`；armv7 用 epoll 时**不链 liburing** | 少一个交叉依赖 | 需 CMake 分支 | `CMakeLists.txt` |
| D4 | fd 关闭收口 | 新增 `disp::cancel_fd()`，关闭路径显式调用 | epoll 下 fd 一关，在飞单永远收不到完成，账本会泄漏 | 02/03/04 各加一处调用 | `ipc.cc`/`net.cc`/`tmr.cc` |
| D5 | 写语义 | epoll 后端内部**写满或出错才报完成**；同时修 ipc 短写 offset | `on_write_done` 目前忽略 `io.bytes`，大帧会丢 | 少量逻辑 | `disp_epoll.cc`、`ipc.cc` |
| D6 | 兴趣触发 | **level-triggered** + 按 pending 精确增删 `EPOLLIN/EPOLLOUT` | 实现简单；无 pending 即 `EPOLL_CTL_DEL`，避免空转 | 需维护 interest mask | `disp_epoll.cc` |
| D7 | 测试口径 | 同一测试二进制跑两遍（ctest `ENVIRONMENT`），不在板上跑全量 | 板上 486MB、编译慢；正确性在 x64 验证 | 板上只做冒烟 | `tests/CMakeLists.txt` |

---

## 2. 现状与证据

### 2.1 板子实测

| 项 | 结果 |
|---|---|
| 内核 | `Linux npi 4.19.35-imx6 armv7l` |
| io_uring | `grep -c io_uring /proc/kallsyms` = 0；`syscall(425)` → `errno=38 (ENOSYS)` |
| 编译器 | `g++ 8.3.0`（C++23 / `std::expected` 不支持） |
| CMake | 3.13.4（要求 ≥3.20） |
| 依赖 | 无 Catch2 v3、无 `liburing-dev`、无 ALSA/Boost 开发包 |
| 硬件 | WM8960 声卡（录/放）、`/dev/input/event*`、`/dev/i2c-0/1/4`、WiFi 已联网 |

### 2.2 io_uring 用法清单（仅 `disp.cc`）

| io_uring | 位置 | epoll 对应 |
|---|---|---|
| `io_uring_queue_init` | `Ring::init` | `epoll_create1` |
| `get_sqe + prep_read/write + sqe_set_data64` | `submit_now` | 记 pending + `EPOLL_CTL_ADD/MOD` |
| `io_uring_for_each_cqe + cq_advance` | `harvest_into_queue` | `epoll_wait` 后自行 `read/write` |
| `io_uring_submit_and_wait(1)` | `run` | `epoll_wait(-1)` |

### 2.3 已确认的调用面

- `submit_op` 站点：`04-timer/tmr.cc:277`、`03-net/net.cc:199/276`、`03-net/terminal.cc:120/139`、`02-ipc/ipc.cc:502/528/633/653/733/740/820`。
- 全部是 **fd 上的读/写**（eventfd、timerfd、UDS、socket），无 accept/connect/sendmsg 等 opcode。
- `net.cc:140`、`terminal.cc:381` 的 socket 已是 `O_NONBLOCK`；`ipc.cc:884` 的 connect fd **是阻塞的**；`ipc.cc:323` 的 ShmRing eventfd 是**阻塞形**。
- `05` 事务 IO 走线程池 `disp::submit`，不占申请单；`05` 流式走 ALSA 阻塞 API + 工作线程，不占申请单。

---

## 3. 任务表

### P0 基线（0.5 人日）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T0.1 | 环境固化 | — | 记录板子 SSH/串口/IP/系统版本/`ctest` 结果 | 清单可复现 |
| T0.2 | 备份 | 板子 | 备份 `/boot`、`/etc/wpa_supplicant`、`/opt/backup/uboot` 信息 | 可回滚 |
| T0.3 | 分支 | — | `feat/epoll-backend` | — |

### P1 后端抽象（1 人日）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T1.1 | 内部接口 | `src/01-dispatcher/disp_proactor_interface.h`（新增） | `struct Completion{int64_t res; OpCtx* op;}`；`class Proactor{arm / wait / cancel_fd}` | 编译通过 |
| T1.2 | uring 平移 | `src/01-dispatcher/disp_uring.cc`（新增） | 现有 `Ring` 代码移入，实现 `Proactor`；`DOLL_HAS_URING` 条件编译 | 行为与现状一致 |
| T1.3 | 编排改造 | `src/01-dispatcher/disp.cc` | 删除 `Ring`；`submit_now`→`proactor.arm`；`harvest`→遍历 `Completion`；`run`→`proactor.wait`；`create` 选后端 | x64 全量绿 |
| T1.4 | 选择与强制 | `disp.cc` + CMake | `auto/uring/epoll`；`DOLL_DISP_BACKEND` 环境变量 | 强制 epoll 未实现时给清晰错误 |

### P2 epoll 后端（1.5 人日）

| ID | 任务 | 具体改动 | 验收 |
|---|---|---|---|
| T2.1 | 收发表 | `epoll_fd` + `fd→{rd, wr}`（细则 A.1） | 基础收发通 |
| T2.2 | `arm` | 登记 pending；按方向 `EPOLL_CTL_ADD/MOD`（A.1/A.2） | interest 精确 |
| T2.3 | `wait` | `epoll_wait`；对就绪 fd 执行一次 `read/write`；生成 `Completion`（A.3~A.5） | 与 uring 语义一致 |
| T2.4 | 错误/EOF | `EPOLLERR/EPOLLHUP`；read=0 透传（A.3/A.4） | EOF 用例过 |
| T2.5 | 部分写 | 循环写到 `EAGAIN`，保留 pending；写完或出错才报完成（A.5） | 大帧用例过 |
| T2.6 | `cancel_fd` | 为在飞单合成 `-EBADF` 完成项（A.6） | 关闭用例过 |
| T2.7 | 空转防护 | 某方向无 pending 时 `EPOLL_CTL_DEL`（A.2） | CPU 不空转 |

### P3 fd 生命周期与语义对齐（1 人日）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T3.1 | 关闭路径收口 | `ipc.cc:561/1000`、`net.cc:104/658`、`tmr.cc` 析构 | 关闭前 `disp::cancel_fd`（A.7） | 在飞单不泄漏 |
| T3.2 | ipc connect fd | `ipc.cc:884` | 补 `O_NONBLOCK` | 读不卡事件循环 |
| T3.3 | ShmRing eventfd | `ipc.cc:323` | 统一非阻塞（或在后端 arm 时设置） | 行为不变 |
| T3.4 | ipc 短写 | `ipc.cc on_write_done` | 按 offset 续写，写完再释放缓冲 | 大帧不丢 |
| T3.5 | fd 属性审计 | 02/03/04/05 | 所有 `submit_op` 站点确认非阻塞/可 epoll | 清单归档 |

### P4 全量回归（1 人日）

| ID | 任务 | 验收 |
|---|---|---|
| T4.1 | ctest 双后端（`ENVIRONMENT DOLL_DISP_BACKEND=...`） | 370×2 全绿 |
| T4.2 | 新增用例：EOF、短写、fd 关闭带在飞单、取消迟到、多 fd、同 fd 全双工、stop drain | 全绿 |
| T4.3 | e2e：`tests/e2e/dialog_mock.sh` 双后端 | 通过 |
| T4.4 | 稳定性：核心用例循环 20 次；ASan 跑一遍 | 无崩溃/泄漏 |

### P5 armv7 交叉编译（1 人日）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T5.1 | 工具链 | — | 装 `g++-13-arm-linux-gnueabihf`（sudo 或 `apt-get download + dpkg -x`） | 能编 hello |
| T5.2 | sysroot | `sysroot/` | buster armhf（glibc 2.28） | 链接无 `GLIBC_2.3x not found` |
| T5.3 | toolchain 文件 | `cmake/toolchain-armv7.cmake`（新增） | armv7-a + NEON + hard-float + sysroot | configure 通过 |
| T5.4 | 构建分支 | `CMakeLists.txt` | armv7 epoll 不链 liburing；修 `vendor/sysroot` 的 x86 写死路径 | arm 构建不找 x86 库 |
| T5.5 | Catch2 | `tests/CMakeLists.txt` | 目标构建跳过测试（或交叉 Catch2 v3） | 决策并落地 |
| T5.6 | 产物 | — | `doll-hub/ai/net/stio/dialog` | `file`/`readelf` 为 ARM |

### P6 上板冒烟（1 人日）

| ID | 任务 | 验收 |
|---|---|---|
| T6.1 | scp 二进制 + data | 校验和一致 |
| T6.2 | `doll-hub` + 子进程（mock ASR/TTS） | 星型链路通 |
| T6.3 | ALSA 采集/播放、touch/i2c 探测 | 设备可用 |
| T6.4 | 记录 CPU / RSS / 延迟 | 数据归档 |
| T6.5 | 断线/重启恢复、stop 收口 | 无残留进程 |

### P7 收尾（0.5 人日）

| ID | 任务 | 文件 | 验收 |
|---|---|---|---|
| T7.1 | 01 文档 | `doc/modules/01-dispatcher.md` | Uring 改为「可插后端」 |
| T7.2 | 架构与选型 | `doc/Architecture.md`、`doc/tech-stack.md`、`README.md` | 与代码一致 |
| T7.3 | 构建/部署脚本 | `tools/` | 一键复现 |
| T7.4 | 回滚说明 | 本文档 | 可操作 |

---

## 4. 进度排布（按天）

| 天 | 内容 | 出口 |
|---|---|---|
| D1 | P0（0.5）+ P1 开始 | 分支就绪、接口定稿 |
| D2 | P1 完成 | x64 uring 全绿 |
| D3 | P2.1~P2.5 | epoll 基础收发 + 短写 |
| D4 | P2.6~P2.7 + P3 | 关闭收口 + 非阻塞审计 |
| D5 | P4 | 双后端全量绿 |
| D6 | P5 | armv7 ELF 产出 |
| D7 | P6 | 板上 mock 链路通 |
| D8 上午 | P7 | 文档/脚本 |

---

## 5. 验收标准（DoD）

- [x] x64：`uring` 与 `epoll` 两套后端，全量测试绿（实测 424/424，基线 370 后 P4 增量）
- [x] epoll：无 fd 泄漏、无空转、无短写丢帧、关闭在飞单能收口（P3/P4 用例 + 板上收口冒烟）
- [x] armv7：5 个可执行文件产出，glibc 2.28 可运行（file/readelf 验证 max GLIBC_2.28，板上 rc=0）
- [x] 板上：四进程星型 + mock 对话 ≥10 轮（单次 10/10 status=0）
- [x] 板上：连续运行 ≥30 分钟无崩溃、RSS 无持续增长（32 分钟长稳：173 轮 mock 链路、fail=0、各轮采样 RSS 恒定 3204KB、结束残留进程 0，见 §12.4）
- [x] 文档与脚本可复现，旧后端可一键切回（`tools/build_armv7.sh` + `DOLL_DISP_BACKEND`，回滚见 §12.3）

**非范围**：换内核、真 ASR/TTS 模型上板、io_uring 高级特性（multishot / fixed files / registered buffers）、管道与线程池重构。

---

## 6. 风险与应对

| 风险 | 概率 | 影响 | 应对 |
|---|---|---|---|
| fd 关闭时在飞单泄漏 | 高 | 高 | `cancel_fd` + 专测（T3.1/T4.2） |
| 阻塞 fd 卡死事件循环 | 中 | 高 | T3.2/T3.5 审计；后端兜底设非阻塞 |
| 短写/`EAGAIN` 被当 `kTypeError` | 中 | 高 | T2.5 写满再完成；T3.4 offset |
| level-trigger 空转 | 中 | 中 | T2.7 interest mask 精确增删 |
| 完成批顺序假设被打破 | 低 | 中 | 单 fd 单读单写保序；补顺序用例 |
| 交叉 glibc 不兼容 | 中 | 中 | buster sysroot；必要时 `-static-libstdc++` |
| Catch2 v3 交叉困难 | 中 | 低 | T5.5 目标构建跳过测试 |
| 板上内存不足（486MB） | 中 | 中 | mock 先行；sherpa 模型后续单列 |

---

## 7. 备选轨道：升内核（不并入主线）

| 阶段 | 内容 | 人日 | 风险 |
|---|---|---|---|
| K1 | mainline 6.1 LTS + 交叉内核编译 | 1.5 | 中 |
| K2 | EVK 基线 DTS + 板级外设（LCD/触摸/声卡/WiFi）移植 | 2~4 | 高 |
| K3 | U-Boot 2020.10 手动 `bootz` 验证 + 回滚方案 | 1 | 中 |
| K4 | io_uring 验证 + 全量回归 | 1 | 中 |
| **合计** | | **5.5~7.5** | 高 |

> 说明：板子只有 eMMC 无 SD 卡槽、当前内核无 `CONFIG_KEXEC`，新内核只能走 U-Boot 手动 `bootz` 验证；升级内核只解决 io_uring，C++23 交叉编译仍要做。

---

## 8. 已确认决策（2026-12-04）

| # | 问题 | 结论 |
|---|---|---|
| Q1 | 本轮验收目标 | **mock 假语音链路优先**（不装真模型）；真 ASR/TTS 留待后续单列 |
| Q2 | WSL 工具链安装 | **使用 sudo 安装**交叉工具链（凭据不落仓库/文档） |
| Q3 | 测试期重启板子 | **允许随时重启**（断线/恢复测试直接做） |
| Q4 | 计划文件位置 | 本文档 `doc/plans/plan-epoll-backend.md` 即归档位置 |

> 范围影响：P5 可用 apt 直装；P6 只验 mock 链路；P3/P6 的恢复测试无需额外协调。

---

## 9. 附录 A：epoll 后端操作细则（实现用）

> 数据结构与契约见 [../epoll-backend.md](../epoll-backend.md)；本附录只写操作顺序。

### A.1 `arm`

1. `op.fd < 0` → 返回 `false`。
2. `fcntl(fd, F_SETFL, flags | O_NONBLOCK)`。
3. `slots_[op.fd]` 取 `Slot`。
4. `op.kind == kSocketWrite` 选 `wr`，否则选 `rd`；该槽已有 `op` → 返回 `false`。
5. 绑定 `op`，`off = 0`。
6. `sync_fd(fd, slot)`。

### A.2 `sync_fd`

1. `mask = (rd.op ? EPOLLIN : 0) | (wr.op ? EPOLLOUT : 0)`。
2. `mask == 0`：`added` 则 `EPOLL_CTL_DEL`；从 `slots_` 删除；返回。
3. `added ? EPOLL_CTL_MOD : EPOLL_CTL_ADD`，`data.fd = fd`。
4. 成功置 `added = true`。

### A.3 `wait`

1. `epoll_wait(epfd_, events, 64, -1)`；`EINTR` 重试。
2. 对每个事件：`slots_.find(fd)`，未命中跳过。
3. 有 `rd.op` 且事件含 `EPOLLIN|EPOLLHUP|EPOLLERR` → A.4。
4. 有 `wr.op` 且事件含 `EPOLLOUT|EPOLLHUP|EPOLLERR` → A.5。
5. `sync_fd`。
6. 返回本批完成项数量。

### A.4 读

1. `read(fd, op->buf, op->len)`。
2. `>= 0` → 清 `rd.op`，完成 `{rc, op}`（0 = EOF）。
3. `EINTR` / `EAGAIN` / `EWOULDBLOCK` → 保留 pending。
4. 其它 → 清 `rd.op`，完成 `{-errno, op}`。

### A.5 写

1. `while (off < len)`：`write(fd, buf + off, len - off)`。
2. `> 0` → `off += rc`。
3. `EINTR` → 继续。
4. `EAGAIN` / `EWOULDBLOCK` → 保留 `op` 与 `off`，返回。
5. 其它 → 清 `wr.op` / `off`，完成 `{-errno, op}`。
6. 写满 → 清 `wr.op` / `off`，完成 `{len, op}`。

### A.6 `cancel_fd`

1. `slots_.find(fd)`，未命中返回 0。
2. 拷贝 `Slot`，`EPOLL_CTL_DEL`，从 `slots_` 删除。
3. `rd.op` → `{ -EBADF, op, silent = true }`。
4. `wr.op` → `{ -EBADF, op, silent = true }`。

### A.7 关闭调用点

| 位置 | 操作 |
|---|---|
| `ipc.cc close_peer` | `disp::cancel_fd(d, rec->fd)` 后再 `shutdown/close` |
| `ipc.cc stop` | 关闭 peer 前同左 |
| `net.cc client_close` | 关闭连接 fd 前同左 |
| `tmr.cc` 析构 | 关闭 `fd_` 前同左 |

> io_uring 后端 `cancel_fd` 为空实现，上述调用点在 uring 下不改变现行为。

---

## 10. P0 环境固化记录（2026-12-05）

### 10.1 开发机（x64）

| 项 | 值 |
|---|---|
| 分支 | `feat/epoll-backend`（自 `main@eff634d` 切出，基线 `0b055bd` 为其祖先） |
| 构建 | `cmake --build build -j` |
| 测试 | `ctest --test-dir build` → **370/370 通过**（`e2e_dialog_real`、`e2e_dialog_llm_real` 按设计 Skip） |

### 10.2 板子（EmbedFire i.MX6ULL）

| 项 | 值 |
|---|---|
| SSH | `ssh imx6ull` → `debian@npi.local`（Host 见 `~/.ssh/config`，不入库） |
| IP | wlan0 `192.168.31.163/24`；usb0 `192.168.7.2/30`（USB RNDIS） |
| 串口 | 本机未接 USB 串口（`/dev/ttyUSB*` 不存在），调试走 SSH |
| 系统 | Debian 10 buster，内核 `4.19.35-imx6 armv7l`（单核），glibc 2.28 |
| 资源 | 486MB DDR3（记录时 available 352MB），eMMC 根分区 7.1G（已用 907M） |
| 板载工具 | g++ 8.3.0、CMake 3.13.4（均低于工程要求，交叉编译见 P5） |
| io_uring | `grep -c io_uring /proc/kallsyms` = 0（与 §2.1 实测一致） |
| 凭据 | 镜像 banner 公示默认口令，按 Q2 约定不落仓库/文档 |

### 10.3 备份（T0.2，可回滚）

| 内容 | 板上位置 | 本机副本 |
|---|---|---|
| `/boot`（19M） | `/opt/backup/p0-20261205/boot.tar.gz` | `out/backup-p0-20261205/boot.tar.gz` |
| `/etc/wpa_supplicant`（52K） | `…/wpa_supplicant.tar.gz` | 同名副本 |
| U-Boot 镜像（984K） | `…/uboot-images.tar.gz` + `…/uboot.md5` | 同名副本 |

- 校验：本机解包 `uboot-images.tar.gz` 后 `md5sum -c uboot.md5` → 两块镜像 **OK**（与板上原文件一致）。
- 回滚：把对应 tar 解回原路径即可；U-Boot 旧镜像刷写用板上原路径的 `u-boot-mmc.imx` / `u-boot-nand.imx`（`dd` 刷写步骤不在本计划范围，动 U-Boot 前另行确认）。
- `out/` 在 `.gitignore` 内，本机副本不入库；板上副本不受本仓库操作影响。

---

## 11. P3 收口清单（2026-12-05）

### 11.1 申请单 fd 属性（T3.5）

| 提交点 | IO 形 | fd | 非阻塞来源 |
|---|---|---|---|
| 01 `create` 内部唤醒 | `kEventFdWake` | `eventfd(EFD_NONBLOCK)` | 创建即非阻塞 |
| 02 `register_peer` 读单 | `kSocketRead` | accepted / connected UDS | accept / connect 处 `O_NONBLOCK`（P3 补齐） |
| 02 `submit_write` 写单 | `kSocketWrite` | 同 peer fd | 同上（短写按 offset 续写） |
| 02 `ring_for` 唤醒读单 | `kEventFdWake` | ShmRing efd | `eventfd(EFD_CLOEXEC \| EFD_NONBLOCK)`（P3 统一） |
| 02 接管环唤醒读单 | `kEventFdWake` | 对端 efd | 创建端统一非阻塞；后端 `arm` 兜底 |
| 03 net 读写 | `kSocket*` | socket | 建连处 `O_NONBLOCK` |
| 03 terminal 读写 | `kSocket*` | socket | 建连处 `O_NONBLOCK` |
| 04 `rearm_wait` | `kTimerWait` | timerfd | `TFD_NONBLOCK` |
| 05 stio/txio | 线程池 `submit` / 阻塞 ALSA | — | 不占申请单 |

### 11.2 关闭收口点（T3.1）

> §9 A.7 为示例清单；P3 实际收口点以下表为准。

| 关闭点 | 收口动作 |
|---|---|
| 02 `close_peer` | `disp::cancel_fd(peer fd)` → shutdown/close |
| 02 `stop` / `close_connections` | peer fd 与环 efd 全部先 `cancel_fd`，再 close/clear |
| 03 `close_fd`（net） | `disp::cancel_fd(conn fd)` → shutdown/close |
| 03 `close_terminal_fd`（terminal） | 同上 |
| 04 `stop` / `rebuild` | 关 timerfd 前 `cancel_fd` |
| 01 `stop` 排空 | 丢弃 `kTypeSubmitOp` / `kTypeCancelFd`：停后不再上环/改兴趣 |

---

## 12. P5–P7 落地记录与回滚（2026-12-06，T7.4）

### 12.1 P5 落地要点（与计划的偏差）

| 项 | 计划原案 | 实际落地 | 原因 |
|---|---|---|---|
| T5.1 工具链 | apt 装 `g++-13-arm-linux-gnueabihf` | apt 装了，但**最终用自建** `out/gcc-cross`（GCC 13.3.0 `--with-sysroot=sysroot`） | Ubuntu 交叉工具链的 C++ 头（`c++config.h` 按 glibc 2.39 配置）与 buster sysroot 的 glibc 2.28 头不同源，引用 `pthread_cond_clockwait`/`__PTHREAD_SPINS`/`*_time64` 等 2.28 没有的符号 |
| T5.2 sysroot | buster armhf（glibc 2.28） | ✓，另修 17 个 dpkg 绝对符号链接 + 引入宿主 boost 1.83/nlohmann 头（header-only，与 x64 同版本） | 绝对符号链接在宿主悬空 → ld 退回静态 `libpthread.a` 报 `__libc_do_syscall` 未定义；buster boost 1.67 的 `boost::heap` 与 C++17+ 不兼容 |
| T5.4 liburing | armv7 epoll 不链 liburing | ✓（`CMAKE_LIBRARY_ARCHITECTURE` 选目录 + `URING_LIB` 缺失不链） | — |
| T5.5 Catch2 | 跳过 或 交叉 | ✓ 跳过（`DOLL_BUILD_TESTS` 交叉默认 OFF，已确认） | — |
| 预编译 libstdc++ | 计划未预见 | **按 sysroot 重建**（`out/gcc-build`，`make all-target-libstdc++-v3`） | Ubuntu 预编译 `libstdc++.a` 按 glibc 2.39/armhf-64bit-time_t 构建，链 2.28 报 `*_time64`/`__isoc23_*`/`arc4random`/`__libc_single_threaded` 未定义；time64 的 `struct stat` 布局不同，shim 不安全 |

### 12.2 构建入口（T7.3）

- **x64（不变）**：`cmake -S . -B build && cmake --build build -j && ctest --test-dir build`
- **armv7 一键**：`tools/build_armv7.sh [all|sysroot|toolchain|build]`（断点可重跑，已存在步骤自动跳过）
- 强制后端：环境变量 `DOLL_DISP_BACKEND=auto|uring|epoll`（测试双后端已由 ctest `ENVIRONMENT` 登记）

### 12.3 回滚（可操作）

| 要回滚到 | 操作 | 影响 |
|---|---|---|
| 仅回 x64 io_uring 旧行为 | 不用动：x64 构建默认 `auto`→uring，与 P5 前一致（424 用例绿即证明） | 无 |
| 强制走 epoll（同二进制） | `DOLL_DISP_BACKEND=epoll` | 无 |
| 构建层整体回退 | `git revert` 本次提交（改动面：`cmake/toolchain-armv7.cmake` 新增、`CMakeLists.txt`、`.gitignore`、`tools/build_armv7.sh` 新增、4 份文档）——**01 以上契约与业务代码零改动**，revert 后 x64 行为与 `main` 完全一致 | armv7 产物随之消失（重新生成即可） |
| sysroot/工具链 | 删除 `sysroot/`、`out/gcc-cross/`、`out/gcc-build/`、`build-arm/`（全在 `.gitignore`，不入库）；重跑 `tools/build_armv7.sh` 可复现 | 无仓库影响 |
| 板子 | 二进制只放 `~/doll-run/`，不改系统路径/服务；删目录即还原。`/boot`、`/etc/wpa_supplicant`、U-Backup 见 §10.3（P0 已备份，tar 解回原路径即可；动 U-Boot 前另行确认） | 无 |

### 12.4 P6 板上冒烟摘要（2026-12-06）

- T6.1 scp 5 二进制 + data，md5 **5/5 一致**（scp 数次瞬断，逐文件重传收敛；板上有 rsync）
- T6.2 mock 星型链路 rc=0、trace 8 步齐、reply.wav 合法 PCM 16k mono
- T6.3 WM8960 录/放、event0-2、i2c-0/1/4 齐；`arecord`+`aplay` 冒烟通过
- T6.4 5 进程峰值 RSS **17.2MB**、单核峰值 CPU **22%**、`speech_to_audio` 598–776ms
- T6.5 SIGINT/SIGTERM 收口残留进程 0；重启恢复（40s 回连）后复跑 rc=0
- 单次 **10 轮** mock 对话 10/10 status=0、残留 0
- **32 分钟长稳**：173 轮（每轮 2 转）mock 链路 fail=0，各轮间采样 RSS 恒定 **3204KB**（无增长），结束残留进程 0、无 socket 残留
- 观察项：被信号杀的 hub 遗留旧 UDS 文件（`hub_main.cc:372` 的 unlink 只在正常退出路径；`ipc.cc:882` 绑定前只清同名残留）——无功能影响，待后续统一信号收口时一并处理
