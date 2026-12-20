#!/usr/bin/env bash
# e2e_dialog_mock：四进程星型 + WAV 进出 + mock ASR/TTS/LLM，跑两轮并校验输出 WAV。
# DOLL_TRACE=1：子进程输出关键步骤计时；DOLL_LOG_FILE：子进程关键信息写同一日志文件；脚本同时校验。
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
TRACE="$OUT_DIR/trace.log"
LOG="$OUT_DIR/doll.log"

START_NS=$(date +%s%N)
set +e
DOLL_TRACE=1 DOLL_LOG_FILE="$LOG" "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply.wav" \
    --engine mock \
    --turns 2 \
    --once \
    --timeout 30 \
    2>"$TRACE"
RC=$?
set -e
END_NS=$(date +%s%N)

if [[ $RC -ne 0 ]]; then
    cat "$TRACE"
    echo "e2e_dialog_mock: doll-hub failed rc=$RC" >&2
    exit "$RC"
fi
grep -E '^\[trace\]|^\[dialog\]' "$TRACE" || true
for step in speech_begin asr_final llm_first tts_request tts_begin tts_first_pcm tts_done turn_archived; do
    if ! grep -q "dlg ${step}" "$TRACE"; then
        echo "e2e_dialog_mock: missing trace step ${step}" >&2
        exit 1
    fi
done
for ready in "bionic ready" "txio ready"; do
    if ! grep -q "$ready" "$TRACE"; then
        echo "e2e_dialog_mock: missing child trace: $ready" >&2
        exit 1
    fi
done
# 日志文件：四个子进程与 hub 写同一文件，按 pid 区分且行不撕裂
if [[ ! -s "$LOG" ]]; then
    echo "e2e_dialog_mock: log file missing or empty: $LOG" >&2
    exit 1
fi
for pattern in 'dlg turn_archived' 'hub exit'; do
    if ! grep -q "$pattern" "$LOG"; then
        echo "e2e_dialog_mock: missing log line: ${pattern}" >&2
        exit 1
    fi
done
pids=$(sed -n 's/^\[log\] [0-9.]*s \([0-9][0-9]*\) .*/\1/p' "$LOG" | sort -u | wc -l)
if [[ "$pids" -lt 2 ]]; then
    echo "e2e_dialog_mock: expected log lines from multiple processes, got ${pids}" >&2
    exit 1
fi
grep -E '^\[log\]' "$LOG" | head -5
echo "e2e log total $pids pids"
echo "e2e mock total $(( (END_NS - START_NS) / 1000000 )) ms"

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
