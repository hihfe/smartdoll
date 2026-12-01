# data：测试与冒烟夹具

| 文件 | 规格 | 内容/用途 |
|---|---|---|
| `hello.wav` | RIFF/WAVE PCM，16 kHz / 单声道 / 16 bit | 中文短句“你好，我是小玩偶。”；P0 ASR 冒烟与后续 `doll-hub --in data/hello.wav` 默认输入 |

`hello.wav` 由 `vits-zh-hf-fanchen-C` 合成，仅作测试夹具；模型本身不入库。
本仓库约定输入/输出 WAV 统一 16 kHz / 单声道 / 16 bit PCM，详见
[`doc/media.md`](../doc/media.md)。
