# ASR/TTS 轻量档位落地计划（i.MX6ULL · 全离线 · 原模型保留）

> 状态：v0.2 · 2026-12-06 评审修订（落地状态见 §0.1；新增 D8：armv7 预编译库 glibc 2.29 兼容）
> 目标板：i.MX6ULL（Cortex-A7 单核 @900MHz，NEON，无 NPU，512MB DDR3，Debian 10 / glibc 2.28）
> 约束：ASR/TTS **必须全离线**；"说完话 → 开始播"预算 **≤ 5s**（LLM 网络往返另计）
> 原则：**原模型、原默认值、原文档一律不删不改语义**；新模型以"可选档位"加入，切换只靠参数

## 0.1 落地状态（2026-12-06）

| 任务 | 状态 | 证据 |
|---|---|---|
| T0.1 `fetch_sherpa.sh --arch armv7` | ✅ 已落地 | 落 `vendor/sherpa/lib-armv7/`（ELF ARM EABI5） |
| T0.2 armv7 交叉工具链 | ✅ 已落地（由 plan-epoll-backend 合流） | `cmake/toolchain-armv7.cmake`、`tools/build_armv7.sh` |
| T0.3 CMake `lib-armv7` 落点 + 探测告警 | ✅ 已落地 | 交叉构建自动选 `lib-armv7`；未找到时 WARNING 给出落点与获取命令 |
| T1.1/T1.2 ASR/TTS 档位 | ✅ 已落地（命名以实际为准：`--preset lite` + `zipformer-multi-zh`） | `fetch_sherpa.sh:50-55,97-126` |
| T2.1 模型族自动探测 | ✅ 已落地 | `sherpa_pick.cc`（auto → transducer/paraformer，int8 优先） |
| T2.2 zipformer_ctc 分支 | ✅ 已落地 | `src/06-ai/sherpa.cc:76` |
| T2.3 TTS 档位装配 | ✅ 已落地 | `sherpa_pick.cc:108-140` |
| T2.4 env 兜底 | ✅ 已落地（`DOLL_SHERPA_ASR_TYPE`；`DOLL_SHERPA_ARCH` 供 fetch 用） | `ai_options.cc:26-27` |
| T3.1 transducer 真机用例 | ✅ 已落地 | `tests/mech/test_ai_sherpa.cc`（family 用例，按目录族互斥 SKIP） |
| T3.2 板上基准 | ✅ 已落地 | `tools/bench_sherpa.sh` + `tools/apps/asr_bench.cc`（RTF / RSS / 加载耗时） |
| T3.2b 板上冒烟 | ✅ 已落地 | `tools/smoke_armv7.sh`（不加载模型，校验二进制/动态库/libm 版本需求链路） |
| T3.3 四项指标 | ❌ 板上实测未达标（2026-12-06，详见 §0.2） | RTF 3.17 / TTS 首块 66.8s / RSS 179MB；结论：整句 ASR + 整段 TTS 在 A7 上不满足"流畅" |
| P4 文档 | ✅ 本轮补齐 | tech-stack / 06-ai / README / vendor README |

## 0.2 板上实测（2026-12-06，EmbedFire i.MX6ULL / Debian 10 / glibc 2.28 / 单核）

包：`build-arm` 产物 + `vendor/sherpa/lib-armv7`（已改写版本需求）+ zipformer-multi-zh int8 + aishell3 int8。
命令：`tools/bench_sherpa.sh --bin bin/doll-asr-bench --wav-dir data --tts-text 你好`（板端）。

| 指标 | 实测 | T3.3 预算 | 判定 |
|---|---|---|---|
| ASR 模型加载 | 51.9 s | — | — |
| ASR 解码（2.26s 语音） | 7.18 s | RTF ≤ 1.0（目标 0.7） | ❌ **RTF 3.17** |
| TTS 模型加载 | 43.9 s | — | — |
| TTS 首块（"你好"2 字） | **66.8 s** | ≤ 1.5 s | ❌ |
| ASR+TTS 常驻峰值 RSS | 179 MB | ≤ 180 MB | ⚠️ 刚好卡线（无余量） |
| 全链（说完→首播） | 未达标 | ≤ 5 s | ❌（受 ASR+TTS 制约） |

补充：ASR 结果正确（"你好 我 是 小玩偶"）；`doll-hub --engine real` 全链可跑通（ASR→LLM mock→TTS），
但板端启动慢（ASR 58s + TTS 49s，AI 就绪 ~107s），需放大两个等待：
`DOLL_DLG_READY_TIMEOUT_MS`（对话等建流回执，默认 30s）与 `DOLL_AI_RPC_TIMEOUT_MS`（asr_open RPC，默认 30s）。

**结论与后续（D7 依据）**：当前"整句 ASR + 整段 VITS"形态在 Cortex-A7 上不可行。
需求已改为**语音纯本地（不上云）+ 本地意图拦截**，实施见
[plan-local-kws-intent.md](plan-local-kws-intent.md)；云端方案
[plan-cloud-asr-tts.md](plan-cloud-asr-tts.md) 搁置备查。
若坚持本地通用语音：① 启用 `kTypeAsrPartial` 流式 ASR；② TTS 改流式/分句增量合成，
或换更小模型；③ 模型懒加载或进程常驻预热。

> 评审新增结论：**官方 armv7 预编译库要求 GLIBC_2.29**（`.gnu.version_r` 里 libm.so.6 的
> `exp/log/log2/pow`），而目标板是 buster 2.28；`--arch armv7` 拉下来的库直接链接会报错。
> 本轮在获取阶段用 `tools/patch_glibc29.py` 把该版本需求改写为 libm 的 `GLIBC_2.4` 节点，
> 并补动态 `libgcc`，交叉构建、产物链接与**板上装载**均已验证通过；ASR/TTS 精度与
> RTF/RSS 仍需 T3.3 实测定案（回退方案见 D8）。

---

## 0. 摘要

1. 现状：`tools/apps/ai_main.cc` 硬编码 `model_type = "paraformer"`，ASR 只认 `model.int8.onnx`；TTS 的 `pick_file` 已能识别 `vits-aishell3.int8.onnx`。换 ASR 模型族（transducer/CTC）目前需要改代码。
2. 本计划只做两件事：**（a）把模型选择变成"档位"**（default = 现款，lite = 6ULL 档），**（b）补齐 armv7 构建与板上基准**。06 契约（`include/ai.h` 号段/门面）与 `src/06-ai/ai.cc` **零改动**。
3. 原模型保留方式：目录不删、`fetch_sherpa.sh` 默认行为不变、`ai_main` 默认档位不变；新模型落在新目录，旧目录随时可切回。
4. 估算：**约 4~5 人日**（不含板子到货/烧录等待）。

---

## 1. 已定决策

| # | 决策点 | 选择 | 依据 | 代价 | 影响面 |
|---|---|---|---|---|---|
| D1 | 原模型去留 | **全部保留**：`sherpa-onnx-paraformer-zh-small-2024-03-09`、`vits-zh-hf-fanchen-C`、`vits-zh-aishell3`、`vits-piper-en_US-amy-low` 目录不动 | 便于回退与对比；模型目录本就被 gitignore，不占仓库 | 磁盘占用 | 无（仅新增目录） |
| D2 | 档位模型 | ASR 主候选 **zipformer-multi-zh（transducer int8）**、回退 **paraformer-small int8**；TTS 用已支持的 `aishell3 int8` | 换模型族只需 `--asr-dir` 指目录，契约零改动；TTS 零代码 | ASR 精度可能略降 | 仅装配 + `sherpa_pick` |
| D3 | 模型族选择 | **自动探测 + 参数覆盖**：目录内有 `encoder*/decoder*/joiner*` → transducer；有 `model*.onnx` → paraformer；`--asr-type` 强制覆盖 | 现款目录行为逐字节不变；换目录即换模型 | 探测逻辑约 30 行 | 仅 `sherpa_pick.cc` |
| D4 | armv7 库落点 | 新目录 `vendor/sherpa/lib-armv7/`，**不覆盖** `lib/`（x64） | x64 开发机 CI 与板上环境并存 | 多一份 ~20MB 库 | `fetch_sherpa.sh` + 文档 |
| D5 | 交叉编译 | `cmake/toolchain-armv7.cmake`（arm-linux-gnueabihf，`-march=armv7-a -mfpu=neon -mfloat-abi=hard`） | 仓库已有（plan-epoll-backend 合流） | 需厂商/BSP sysroot | 已有文件 |
| D6 | 线程/量化 | 板上固定 `num_threads=1`（单核），优先 int8 | A7 无 dotprod，多线程无收益且抢音频线程 | 无 | 装配参数（契约默认已 1） |
| D7 | 验收以板上实测为准 | 公开 RTF 数据只作初筛，最终按 `T3.3` 指标定档 | A7 数据稀缺且不可信 | 需要板子 | `tools/bench_sherpa.sh` |
| D8 | armv7 官方库 glibc 2.29 × 板 2.28 | **版本需求改写**（`tools/patch_glibc29.py`：把 `.gnu.version_r` 里 libm 的 GLIBC_2.29 需求改指 GLIBC_2.4，hash+名字同步改）+ 动态 `libgcc`；回退方案 = 源码交叉编译 sherpa-onnx（重）或换 glibc≥2.29 镜像 | 官方全部 armv7 版本都要求 2.29（实测 1.8/1.9/1.10/1.12）；垫片方案在板上实测无效（装载器按「文件+版本名+hash」校验），改写才能装载 | 数值实现用 2.28 版 libm（ULP 级差异）；获取的库被本地改写 | `tools/patch_glibc29.py` + `fetch_sherpa.sh` + 文档 |

---

## 2. 任务表

### P0 依赖与构建（不动业务代码）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T0.1 | `fetch_sherpa.sh` 支持 arch | `tools/fetch_sherpa.sh` | 新增 `--arch x64\|armv7`（默认 `x64`，行为不变）；armv7 取 `sherpa-onnx-v1.12.14-linux-arm-gnueabihf-shared.tar.bz2`，落到 `vendor/sherpa/lib-armv7/`；include 复用 | `--arch x64` 输出与现状一致；armv7 目录生成 `libsherpa-onnx-c-api.so`、`libsherpa-onnx-cxx-api.so`、`libonnxruntime.so` |
| T0.2 | 交叉编译工具链 | `cmake/toolchain-armv7.cmake`（已有，plan-epoll-backend 合流） | `CMAKE_SYSTEM_PROCESSOR=arm`、`-march=armv7-a -mfpu=neon -mfloat-abi=hard`、`CMAKE_SYSROOT` 变量、`CMAKE_FIND_ROOT_PATH` | 能完成 configure；找不到 sysroot 时报清晰错误 |
| T0.3 | 库查找路径 | `CMakeLists.txt` | 保持 `DOLL_SHERPA_ROOT` 优先；新增 hint `vendor/sherpa/lib-armv7`（仅当 `CMAKE_SYSTEM_PROCESSOR` 匹配 armv7） | x64 构建 `DOLL_SHERPA_FOUND=ON` 不变；armv7 交叉构建同样 ON |

### P1 模型档位（只增不删）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T1.1 | ASR 模型档位 | `tools/fetch_sherpa.sh` | 实际命名：`--asr-model paraformer-small\|zipformer-zh-en\|zipformer-multi-zh`（默认 `paraformer-small` = 现款）；新模型落独立目录，**不清理旧目录** | 默认下载行为不变；新档目录含完整可装配文件 |
| T1.2 | TTS 档位文档化 | `tools/fetch_sherpa.sh` | 沿用 `--tts-model fanchen\|aishell3\|amy\|all`；改由 `--preset lite` 一键取齐（zipformer-multi-zh + aishell3），不另设 `all-lite` | `--preset lite` 同时取 ASR lite + aishell3 |
| T1.3 | 档位清单 | `vendor/sherpa/README.md` | 新增"档位/组合"表：`default`（16k · 81MB + 121MB）、`lite`（zipformer-small int8 + aishell3 int8）、`en`（amy）；写明适用板型与切换命令 | 文档可直接照做切换 |

### P2 装配代码（最小改动）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T2.1 | ASR 模型族自动探测 | `tools/apps/ai_main.cc` | `pick_asr_config(dir)`：有 `encoder*.onnx`+`decoder*.onnx`+`joiner*.onnx` → `model_type="transducer"` 填三件套；否则 `model*.onnx` → `model_type="paraformer"`；新增 `--asr-type` 覆盖；缺件错误信息列出该族所需全部文件 | 现款 paraformer 目录行为不变（回归用例通过）；zipformer 目录零参数可装配 |
| T2.2 | zipformer-CTC 分支（条件） | `src/06-ai/sherpa.cc` | 仅当 T1.1 选中 CTC 档时新增 `model_type=="zipformer_ctc"` 分支（`model_config.zipformer_ctc.model`）；默认路径不动 | 未选该档时无行为变化 |
| T2.3 | TTS 档位装配确认 | `tools/apps/ai_main.cc` | `pick_file` 顺序保持 fanchen 优先；确认 aishell3 目录只给 `lexicon`、不给 `dict_dir` 也能量 | 指向 aishell3 目录可直接出 PCM（8kHz 由 06 归一化） |
| T2.4 | 环境变量兜底（可选） | `tools/apps/ai_main.cc` | `DOLL_SHERPA_ASR_TYPE` / `DOLL_SHERPA_ARCH`，与既有 `DOLL_LLM_*` 风格一致 | 参数优先、env 次之 |

### P3 测试与板上基准

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T3.1 | 测试扩展 | `tests/mech/test_ai_sherpa.cc` | 保留全部 paraformer/TTS 现有用例；新增 transducer 用例（同一 `DOLL_SHERPA_ASR_DIR`，按目录模型族互斥 SKIP）；端到端用例改用 `pick_asr`，目录即档位 | 未设 env 时全 SKIP；两族目录各自全绿 |
| T3.2 | 基准工具 | `tools/bench_sherpa.sh` + `tools/apps/asr_bench.cc`（新增） | 喂 WAV 目录，输出每条 RTF、峰值 RSS、模型加载耗时；arm 板按 T3.3 预算判 PASS/FAIL，x64 只出读数 | 板上一条命令出表 |
| T3.3 | 验收指标（lite 档） | — | ① 3s 语音 ASR **RTF ≤ 1.0**（目标 ≤0.7）；② TTS 首块（≤12 字）**≤1.5s**；③ `doll-ai` 进程 **RSS ≤ 180MB**；④ VAD 尾部 + ASR + 首句 TTS 首块 **≤ 5s** | 四项达标才定 lite 为 6ULL 默认建议档 |

### P4 文档

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T4.1 | 选型表 | `doc/tech-stack.md` | sherpa-onnx 行补"板级档位"说明与 6ULL 建议 | 与 README 一致 |
| T4.2 | 模块文档 | `doc/modules/06-ai.md` | 真机引擎节补：档位切换、`--asr-type`、6ULL 延迟预算与建议模型 | 契约章节无改动 |
| T4.3 | 运行示例 | `README.md` | 板上运行片段：`--asr-dir/--tts-dir` 指向 lite 档 + 回切 default 的命令 | 照抄可运行 |

---

## 3. 文件改动清单

| 文件 | 类型 | 说明 |
|---|---|---|
| `tools/fetch_sherpa.sh` | 改 | `--arch x64\|armv7`、ASR/TTS 档位（实际命名见 §2 T1.1/T1.2） |
| `cmake/toolchain-armv7.cmake` | 已有 | armv7 交叉编译（plan-epoll-backend 合流） |
| `CMakeLists.txt` | 改 | lib-armv7 落点 + 交叉探测选项（x64 路径不变）+ 交叉补动态 libgcc |
| `tools/patch_glibc29.py` | 新增 | armv7 库 libm 版本需求改写（GLIBC_2.29 → 2.4） |
| `tools/apps/sherpa_pick.cc` | 已有 | ASR 族自动探测（`--asr-type` 覆盖，int8 优先） |
| `src/06-ai/sherpa.cc` | 已有 | zipformer_ctc 分支 |
| `tests/mech/test_ai_sherpa.cc` | 改 | transducer 真机用例；端到端用例改 `pick_asr` |
| `tools/bench_sherpa.sh` | 新增 | 板上 RTF/RSS 基准壳 |
| `tools/smoke_armv7.sh` | 新增 | 板上冒烟：二进制/动态库/libm 版本需求链路（不加载模型） |
| `tools/apps/asr_bench.cc` | 新增 | 基准测量内核（加载/解码/RTF/VmHWM） |
| `vendor/sherpa/README.md` | 改 | `--arch armv7`、lib-armv7、版本需求改写与基准 |
| `doc/tech-stack.md`、`doc/modules/06-ai.md`、`README.md` | 改 | 档位与板级说明 |
| `include/ai.h`、`src/06-ai/ai.cc` | **不改** | 契约与编排零改动 |
| 既有模型目录 | **不删** | 全部保留，随时切回 |

---

## 4. 风险与回退

| 风险 | 触发信号 | 回退/后续 |
|---|---|---|
| **armv7 官方库要求 glibc 2.29** | 板上报 `libm.so.6: version GLIBC_2.29 not found`（已实测） | 已由 `tools/patch_glibc29.py` 在获取阶段改写版本需求并验证板上装载；若板上数值异常 → 源码交叉编译 sherpa-onnx，或换 glibc≥2.29 镜像（D8） |
| zipformer 小模型中文精度不够 | 板上识别错字明显 | 切回 `paraformer-small int8`（默认档，零成本） |
| ASR 仍 RTF > 1 | T3.2 实测超 T3.3 ① | 本期先接受；后续启用 `kTypeAsrPartial` **流式 ASR**（文档已预留，边听边解，把解码时间与说话时间重叠） |
| TTS 首块 > 1.5s | T3.3 ② 超标 | 文本单元切小（M2 侧首句更短）；仍超则降 aishell3 + 8kHz |
| RSS > 180MB | 512MB 板余量不足 | ASR/TTS 二选一常驻 + 按需加载（新增能力，另立计划） |
| 无 io_uring | 板上启动失败 | BSP 内核需 ≥5.1；或另立计划给 01 加 io_uring 回退路径（超出本计划） |

---

## 5. 里程碑

| 里程碑 | 内容 | 出口条件 |
|---|---|---|
| M0 | P0 完成 | x64 回归全绿；armv7 工具链能 configure |
| M1 | P1 完成 | lite 档模型齐备，旧模型未动 |
| M2 | P2 完成 | 现款目录回归通过；lite 目录零参数可装配 |
| M3 | P3 完成 | T3.3 四项指标出数据并定档 |
| M4 | P4 完成 | 文档与脚本一致，可交付 |
