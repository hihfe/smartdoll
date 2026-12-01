#!/usr/bin/env bash
# e2e_dialog_mock：四进程星型 + WAV 进出 + mock ASR/TTS/LLM，跑两轮并校验输出 WAV。
# 用法：dialog_mock.sh <doll-hub 路径> <输出目录>
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"

"$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply.wav" \
    --engine mock \
    --turns 2 \
    --once \
    --timeout 30

python3 - "$OUT_DIR/reply.wav" <<'PY'
import math
import struct
import sys
import wave

path = sys.argv[1]
with wave.open(path, "rb") as wav:
    channels = wav.getnchannels()
    width = wav.getsampwidth()
    rate = wav.getframerate()
    frames = wav.getnframes()
    raw = wav.readframes(frames)

assert channels == 1, f"expected mono, got {channels}"
assert width == 2, f"expected 16-bit, got {width * 8}-bit"
assert rate == 16000, f"expected 16k, got {rate}"
duration = frames / rate
assert duration > 1.0, f"expected >1s audio, got {duration:.3f}s"
samples = struct.unpack("<%dh" % (len(raw) // 2), raw)
rms = math.sqrt(sum(v * v for v in samples) / len(samples))
assert rms > 300, f"expected non-silent audio, rms={rms:.1f}"
print(f"e2e ok: {duration:.3f}s rms={rms:.1f}")
PY
