# ASR/TTS 轻量档位落地计划（i.MX6ULL · 全离线 · 原模型保留）

> 状态：草案 v0.1 · 2026-12-04
> 目标板：i.MX6ULL（Cortex-A7 单核 @900MHz，NEON，无 NPU，512MB DDR3）
> 约束：ASR/TTS **必须全离线**；"说完话 → 开始播"预算 **≤ 5s**（LLM 网络往返另计）
> 原则：**原模型、原默认值、原文档一律不删不改语义**；新模型以"可选档位"加入，切换只靠参数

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
| D2 | 档位模型 | ASR 新增 zipformer/CTC 小模型候选；TTS 直接用已支持的 `aishell3 int8` | TTS 零代码；ASR 只需补模型族分支 | ASR 精度可能略降 | `sherpa.cc` 一个分支 + 装配 |
| D3 | 模型族选择 | **自动探测 + 参数覆盖**：目录内有 `encoder*/decoder*/joiner*` → transducer；有 `model*.onnx` → paraformer；新增 `--asr-type` 强制覆盖 | 现款目录行为逐字节不变；换目录即换模型 | 探测逻辑约 30 行 | 仅 `ai_main.cc` |
| D4 | armv7 库落点 | 新目录 `vendor/sherpa/lib-armv7/`，**不覆盖** `lib/`（x64） | x64 开发机 CI 与板上环境并存 | 多一份 20MB 库 | `fetch_sherpa.sh` + 文档 |
| D5 | 交叉编译 | 新增 `cmake/toolchain-armv7.cmake`（arm-linux-gnueabihf，`-march=armv7-a -mfpu=neon -mfloat-abi=hard`） | 仓库当前无 toolchain 文件 | 需厂商/BSP sysroot | 新增文件 |
| D6 | 线程/量化 | 板上固定 `num_threads=1`（单核），优先 int8 | A7 无 dotprod，多线程无收益且抢音频线程 | 无 | 装配参数 |
| D7 | 验收以板上实测为准 | 公开 RTF 数据只作初筛，最终按 `T3.3` 指标定档 | A7 数据稀缺且不可信 | 需要板子 | `tools/bench_sherpa.sh` |

---

## 2. 任务表

### P0 依赖与构建（不动业务代码）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T0.1 | `fetch_sherpa.sh` 支持 arch | `tools/fetch_sherpa.sh` | 新增 `--arch x64\|armv7`（默认 `x64`，行为不变）；armv7 取 `sherpa-onnx-v1.12.14-linux-arm-gnueabihf-shared.tar.bz2`，落到 `vendor/sherpa/lib-armv7/`；include 复用 | `--arch x64` 输出与现状一致；armv7 目录生成 `libsherpa-onnx-c-api.so`、`libsherpa-onnx-cxx-api.so`、`libonnxruntime.so` |
| T0.2 | 交叉编译工具链 | `cmake/toolchain-armv7.cmake`（新增） | `CMAKE_SYSTEM_PROCESSOR=arm`、`-march=armv7-a -mfpu=neon -mfloat-abi=hard`、`CMAKE_SYSROOT` 变量、`CMAKE_FIND_ROOT_PATH` | 能完成 configure；找不到 sysroot 时报清晰错误 |
| T0.3 | 库查找路径 | `CMakeLists.txt` | 保持 `DOLL_SHERPA_ROOT` 优先；新增 hint `vendor/sherpa/lib-armv7`（仅当 `CMAKE_SYSTEM_PROCESSOR` 匹配 armv7） | x64 构建 `DOLL_SHERPA_FOUND=ON` 不变；armv7 交叉构建同样 ON |

### P1 模型档位（只增不删）

| ID | 任务 | 文件 | 具体改动 | 验收 |
|---|---|---|---|---|
| T1.1 | ASR 模型档位 | `tools/fetch_sherpa.sh` | 新增 `--asr-model paraformer-small\|zipformer-small\|zipformer-ctc-small`（默认 `paraformer-small` = 现款）；新模型落独立目录，**不清理旧目录** | 默认下载行为不变；新档目录含完整可装配文件 |
| T1.2 | TTS 档位文档化 | `tools/fetch_sherpa.sh` | 沿用现有 `--tts-model fanchen\|aishell3\|amy\|all`；新增档位组合 `all-lite`（zipformer-small + aishell3）便于一键取齐 | `--tts-model all-lite` 同时取 ASR lite + aishell3 |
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
| T3.1 | 测试扩展 | `tests/mech/test_ai_sherpa.cc` | 保留全部 paraformer/TTS 现有用例；新增 transducer 配置用例（`DOLL_SHERPA_ASR_DIR` 指向 zipformer 时跑，否则 SKIP）；新增 aishell3 目录用例 | 未设新 env 时全 SKIP；既有用例全绿 |
| T3.2 | 基准脚本 | `tools/bench_sherpa.sh`（新增） | 喂 `test_wavs/*.wav`，输出每条 RTF、峰值 RSS、模型加载耗时；可用 `DOLL_TRACE=1` 对齐现有追踪 | 板上一条命令出表 |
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
| `tools/fetch_sherpa.sh` | 改 | arch、ASR/TTS 档位、`all-lite` |
| `cmake/toolchain-armv7.cmake` | 新增 | armv7 交叉编译 |
| `CMakeLists.txt` | 改 | lib-armv7 查找 hint（x64 路径不变） |
| `tools/apps/ai_main.cc` | 改 | ASR 族自动探测 + `--asr-type` + env 兜底 |
| `src/06-ai/sherpa.cc` | 条件改 | 仅选 CTC 档时加分支 |
| `tests/mech/test_ai_sherpa.cc` | 改 | 新增 transducer / aishell3 用例 |
| `tools/bench_sherpa.sh` | 新增 | 板上 RTF/RSS 基准 |
| `vendor/sherpa/README.md` | 改 | 档位表 |
| `doc/tech-stack.md`、`doc/modules/06-ai.md`、`README.md` | 改 | 档位与板级说明 |
| `include/ai.h`、`src/06-ai/ai.cc` | **不改** | 契约与编排零改动 |
| 既有模型目录 | **不删** | 全部保留，随时切回 |

---

## 4. 风险与回退

| 风险 | 触发信号 | 回退/后续 |
|---|---|---|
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
