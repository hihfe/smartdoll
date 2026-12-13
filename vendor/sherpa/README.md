# vendor/sherpa：sherpa-onnx 真机引擎依赖

06 AI 的可选真机 ASR/TTS 后端。**未放置动态库时 CMake 自动回退到桩工厂**（`make_sherpa_*` 返回 `kEngine`），不影响构建与既有测试。

| 件 | 版本 | 来源 | 落点 |
|---|---|---|---|
| C API 头 | v1.12.14 (Apache-2.0) | `sherpa-onnx/c-api/c-api.h` | `include/sherpa-onnx-c-api.h`（已入库，架构无关） |
| 动态库（x64） | v1.12.14 linux-x64 shared | GitHub Release `sherpa-onnx-v1.12.14-linux-x64-shared.tar.bz2` | `lib/`（gitignore，本地/目标机放置） |
| 动态库（aarch64） | v1.12.14 linux-aarch64 shared-cpu | GitHub Release `sherpa-onnx-v1.12.14-linux-aarch64-shared-cpu.tar.bz2` | `lib-aarch64/`（gitignore；`--arch aarch64` 获取） |

## 为什么锁定 v1.12.14

sherpa-onnx v2.0.0 起 VITS 的 `--vits-data-dir` 被废弃，文本输入必须由外部音素化器
（如 piper_phonemize）转成 `phoneme_codepoints`，否则 `espeak-ng-data` 不生效。
v1.12.14 仍支持 `data_dir` + 文本直入，适配层零额外依赖；升级 v2 时需同时引入音素化，
只改 `src/06-ai/sherpa.cc`，06 契约不动。

## 获取

```bash
tools/fetch_sherpa.sh              # 只取动态库（约 27MB 压缩包）
tools/fetch_sherpa.sh --models     # 另取 ASR + 默认中文 TTS（fanchen-C）

# 轻量档一次取齐：ASR zipformer-multi-zh + TTS icefall（显式 --asr-model/--tts-model 可覆盖）
tools/fetch_sherpa.sh --models --preset lite

# aarch64（RK3568 交叉）动态库 → vendor/sherpa/lib-aarch64/（头复用 include/，模型与架构无关）
tools/fetch_sherpa.sh --arch aarch64           # 只取库
tools/fetch_sherpa.sh --models --preset lite --arch aarch64   # 库 + lite 模型

# ASR 换模型族（各落独立目录，原 paraformer 目录保留）
tools/fetch_sherpa.sh --models --asr-model zipformer-multi-zh   # 中文 transducer
tools/fetch_sherpa.sh --models --asr-model zipformer-zh-en      # 中英 transducer
tools/fetch_sherpa.sh --models --asr-model all                  # 三种 ASR 全取

# 需要回退/对比候选时再显式指定
tools/fetch_sherpa.sh --models --tts-model icefall    # 轻量中文默认（推荐）
tools/fetch_sherpa.sh --models --tts-model aishell3   # 中文回退，原生 8 kHz
tools/fetch_sherpa.sh --models --tts-model piper      # 更小更快，但模型卡 Non-commercial
tools/fetch_sherpa.sh --models --tts-model amy        # 英文回退

# 唤醒词 KWS（可选，与 ASR/TTS 同库；只下 KWS，不动 ASR/TTS 目录）
tools/fetch_sherpa.sh --kws-model wenetspeech
# -> vendor/sherpa/models/sherpa-onnx-kws-zipformer-wenetspeech-3.3M-2024-01-01
#    词表格式 <tokens> @<文本>，详见 data/kws/README.md
tools/fetch_sherpa.sh --models --tts-model all        # 四个 TTS 全取
```

脚本默认走 `https://gh-proxy.com/` 前缀；直连可用 `GH_PROXY= tools/fetch_sherpa.sh`。
模型目录已被 `.gitignore` 忽略，不入库。

## 测试用模型

| 用途 | 模型 | 原生采样率 | 装配要点 | 环境变量 |
|---|---|---|---|---|
| ASR | `sherpa-onnx-paraformer-zh-small-2024-03-09` | 16 kHz | `model.int8.onnx` + `tokens.txt` | `DOLL_SHERPA_ASR_DIR` |
| TTS 轻量默认（推荐） | `vits-icefall-zh-aishell3` | 22.05 kHz | `model.onnx` + `tokens.txt` + `lexicon.txt`（`rule.far` 不用） | `DOLL_SHERPA_TTS_DIR` |
| TTS 质量默认 | `vits-zh-hf-fanchen-C` | 16 kHz | `vits-zh-hf-fanchen-C.onnx` + `tokens.txt` + `lexicon.txt` + `dict/` | `DOLL_SHERPA_TTS_DIR` |
| TTS 回退 | `vits-zh-aishell3` | 8 kHz | `vits-aishell3.onnx` + `tokens.txt` + `lexicon.txt` | `DOLL_SHERPA_TTS_DIR` |
| TTS 英文回退 | `vits-piper-en_US-amy-low` | 16 kHz | `en_US-amy-low.onnx` + `tokens.txt` + `espeak-ng-data/` | `DOLL_SHERPA_TTS_DIR` |

> fanchen-C 的模型元数据带 `jieba=1`，**必须同时给 `dict_dir`**（压缩包内的 `dict/`），
> 否则 sherpa 报 `Please provide --vits-dict-dir for Chinese TTS models using jieba`。
> `SherpaTtsConfig` 已支持 `lexicon` / `dict_dir`，P0 冒烟已验证。

## 模型族与档位（装配侧）

`doll-ai` 按 `--asr-dir` 目录内容自动探测模型族（`--asr-type` / `DOLL_SHERPA_ASR_TYPE`
可强制覆盖）；TTS 按目录内 `vits-*.onnx` 自动装配。**旧目录行为不变，全部保留可切回**：

| 档位 | ASR 目录内文件 | 装配结果 |
|---|---|---|
| paraformer（默认） | `model.int8.onnx` + `tokens.txt` | `model_type=paraformer` |
| transducer（zipformer） | `encoder*.onnx` + `decoder*.onnx` + `joiner*.onnx` + `tokens.txt` | `model_type=transducer`，同族 int8 优先 |
| zipformer-ctc | `model*.onnx` + `tokens.txt` | `--asr-type zipformer_ctc` 显式指定 |

TTS 侧同一模型族内 **int8 优先**（板端内存），`lexicon.txt` / `dict/` / `espeak-ng-data/`
按存在与否自动带上。换档只需把 `--asr-dir` / `--tts-dir` 指向新目录；切回旧档指回原目录即可。

不设置环境变量时真机用例 SKIP；设置了但模型或 WAV 缺失会失败。

## 手工冒烟（wav→text / text→wav）

```bash
# 输入 WAV 默认用仓库内 data/hello.wav；也可用 DOLL_SHERPA_ASR_WAV 指定
DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-paraformer-zh-small-2024-03-09 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-zh-hf-fanchen-C \
DOLL_SHERPA_TTS_OUT=/tmp/doll-reply.wav \
ctest --test-dir build -R test_ai_sherpa --output-on-failure

# 只跑真机用例（沿用上面环境变量；失败信息带识别文本/时长/RMS）
build/tests/test_ai_sherpa "[06][sherpa][real][integration]"
```

- `wav→text`：`06：真机端到端——WAV 进 06 ASR 出文字`，断言识别文本非空；失败时 `CAPTURE` 输出文本。
- `text→wav`：`06：真机端到端——文本进 06 TTS 出 PCM 块`，断言 16 kHz / 时长 > 1 s / RMS 高于静音；
  设置 `DOLL_SHERPA_TTS_OUT` 时把 PCM 写成 16k/mono/16bit WAV 供试听。
- WAV 规格：输入输出统一 16 kHz / 单声道 / 16 bit PCM（见 [../../doc/media.md](../../doc/media.md)）。

## 板端（RK3568 / aarch64，glibc 2.35）

sherpa-onnx v1.12.14 的官方 aarch64 预编译库只要求 **GLIBC_2.17 / GLIBCXX_3.4.19**，
目标板 Buildroot glibc 2.35、libstdc++ 6.0.28（GLIBCXX 3.4.28）直接满足，
无需额外改写版本需求，也不需要为 32 位 ARM 的 `__aeabi_*` 补动态 libgcc。

**板上部署**：可执行文件需要能搜到 `libsherpa-onnx-c-api.so`、`libonnxruntime.so`。
把两个 `.so` 放到同一目录并设 `LD_LIBRARY_PATH`（或安装到 `/usr/local/lib`）。

**板上基准**（RTF ≤1.0 / TTS 首块 ≤1.5s / RSS ≤600MB，仅 aarch64 板判 PASS/FAIL）：

```bash
# 到板第一步：不加载模型，验证二进制/动态库/GLIBC 链路
tools/smoke_arm64.sh

DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-zipformer-multi-zh-hans-2023-9-2 \
DOLL_SHERPA_TTS_DIR=vendor/sherpa/models/vits-icefall-zh-aishell3 \
    tools/bench_sherpa.sh          # 自动用 build-arm64/tools/doll-asr-bench
```

### RK3568 实测（2026-12-11）

板上 4×Cortex-A55 / 2GB，`LD_LIBRARY_PATH=/opt/doll/lib`，模型放 `/opt/doll/models`。

| 项 | 模型 | 配置 | 读数 |
|---|---|---|---|
| ASR | `sherpa-onnx-paraformer-zh-small` int8 | 1 线程 | load **26.5s**，RTF **0.174**，RSS **299MB**，识别“你好我是小玩偶” |
| TTS | `vits-zh-hf-fanchen-C` fp32 | 1 线程 | load **23.4s**，首块 **28.5s**，RSS **401MB** |
| TTS | `vits-zh-aishell3` int8 | 1 线程 | load **24.2s**，首块 **12.9s**，RSS **168MB** |
| TTS | `vits-zh-aishell3` int8 | 4 线程 | 首块 **10.4s**，RSS **160MB** |
| TTS | `vits-icefall-zh-aishell3` | 1 线程 | load **15.3s**，首块 **1.91s**，RSS **126MB** |
| TTS | `vits-icefall-zh-aishell3` | 4 线程 | 首块 **0.97s**，RSS **126MB** |
| 完整 real 链路 | paraformer-small + icefall | 4 线程 | ASR 终稿 **0.47s**，TTS 首块 **1.15s**，说完→首播 **1.64s** |
| （旧对比）完整 real 链路 | paraformer-small + aishell3 int8 | 4 线程 | ASR 终稿 **0.37s**，TTS 首块 **12.4s**，说完→首播 **12.8s** |

**结论**：ASR 已满足交互预算；**`vits-icefall-zh-aishell3` + 4 线程使 TTS 首块 0.97s、说完→首播 1.64s，已进入 1.5s/5s 预算**。
`fanchen-C`/`aishell3` 仍偏慢，保留作质量对比。`piper` int8 更快，但模型卡为 Non-commercial，商用需换许可。

TTS 线程默认 `min(4, CPU 核数)`；ASR 默认 1。可用环境变量覆盖：

```bash
DOLL_SHERPA_ASR_THREADS=4 DOLL_SHERPA_TTS_THREADS=4 ...
```

轻量部署 `vits-icefall-zh-aishell3` 只需 `model.onnx` + `tokens.txt` + `lexicon.txt`（约 32MB）；
当前适配层不读 `rule.far`。

## 构建

```bash
cmake -S . -B build -DDOLL_WITH_SHERPA=ON      # 默认 ON，找到库即启用
cmake --build build -j
```

也可用 `-DDOLL_SHERPA_ROOT=/path/to/root` 指向含 `include/`、`lib/` 的自定义安装。
