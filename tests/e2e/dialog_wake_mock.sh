#!/usr/bin/env bash
# e2e_dialog_wake_mock：四进程星型 + 假 KWS——空闲收到唤醒后才开会话，再跑一轮对话。
# 校验：trace 出现 wake_hit，且之后仍有 speech_begin/turn_archived；输出 WAV 非静音。
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
TRACE="$OUT_DIR/trace.log"

set +e
DOLL_TRACE=1 "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply.wav" \
    --engine mock \
    --wake-mock \
    --turns 1 \
    --once \
    --timeout 45 \
    2>"$TRACE"
RC=$?
set -e

if [[ $RC -ne 0 ]]; then
    cat "$TRACE"
    echo "e2e_dialog_wake_mock: doll-hub failed rc=$RC" >&2
    exit "$RC"
fi
grep -E '^\[trace\]|^\[dialog\]' "$TRACE" || true
for step in wake_hit speech_begin asr_final turn_archived; do
    if ! grep -q "dlg ${step}" "$TRACE"; then
        echo "e2e_dialog_wake_mock: missing trace step ${step}" >&2
        exit 1
    fi
done
# 唤醒必须发生在会话开始之前：wake_hit 行早于 speech_begin 行。
wake_line=$(grep -n "dlg wake_hit" "$TRACE" | head -1 | cut -d: -f1)
speech_line=$(grep -n "dlg speech_begin" "$TRACE" | head -1 | cut -d: -f1)
if [[ -z "$wake_line" || -z "$speech_line" || "$wake_line" -ge "$speech_line" ]]; then
    echo "e2e_dialog_wake_mock: wake_hit not before speech_begin" >&2
    exit 1
fi

python3 - "$OUT_DIR/reply.wav" <<'PY'
import math
import struct
import sys
import wave

path = sys.argv[1]
with wave.open(path, "rb") as wav:
    assert wav.getnchannels() == 1, "expected mono"
    assert wav.getsampwidth() == 2, "expected 16-bit"
    assert wav.getframerate() == 16000, "expected 16k"
    frames = wav.getnframes()
    raw = wav.readframes(frames)
duration = frames / 16000
assert duration > 0.5, f"expected >0.5s audio, got {duration:.3f}s"
samples = struct.unpack("<%dh" % (len(raw) // 2), raw)
rms = math.sqrt(sum(v * v for v in samples) / len(samples))
assert rms > 300, f"expected non-silent audio, rms={rms:.1f}"
print(f"e2e wake ok: {duration:.3f}s rms={rms:.1f}")
PY
