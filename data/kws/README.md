# 唤醒词表（sherpa-onnx KWS）

每行一条关键词，格式：

```text
<tokens> @<显示文本>
```

- `<tokens>` 必须与所用模型目录里的 `tokens.txt` 一致（中文 zipformer KWS 通常是拼音 token，空格分隔）。
- `@` 后是命中时回显/日志用的文本。
- 以 `#` 开头或空行忽略。

示例（`sherpa-onnx-kws-zipformer-wenetspeech-3.3M-2024-01-01`）：

```text
x iǎo x ī @小希
```

模型压缩包通常自带 `test_wavs/test_keywords.txt`，可先对照它确认 token 拼写，再替换成自己的唤醒词。
