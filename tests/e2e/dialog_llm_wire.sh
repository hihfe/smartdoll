#!/usr/bin/env bash
# e2e_dialog_llm_wire：用本地假上游验证 06→02→03 的真实 HTTP/SSE 线格式。
# 不依赖模型与外网：ASR/TTS 走 mock，LLM 经 --llm-url 直连假上游的 TCP 服务。
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
cd "$ROOT"

TRACE="$OUT_DIR/trace.log"
PORT_FILE="$OUT_DIR/llm-port"
REPORT="$OUT_DIR/llm-report.json"
SERVER_LOG="$OUT_DIR/llm-server.log"
REPLY="我来自本地假上游。"
EXPECTED_USER="介绍一下自己"
KEY="wire-test-key"
MODEL="wire-test-model"

EXPECTED_REPLY_BYTES=$(python3 - "$REPLY" <<'PY'
import sys
print(len(sys.argv[1].encode("utf-8")))
PY
)

python3 tests/e2e/fake_llm_server.py \
    --port-file "$PORT_FILE" \
    --report "$REPORT" \
    --key "$KEY" \
    --model "$MODEL" \
    --user "$EXPECTED_USER" \
    --reply "$REPLY" \
    2>"$SERVER_LOG" &
SERVER_PID=$!
cleanup() {
    kill "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
}
trap cleanup EXIT

for _ in $(seq 1 100); do
    if [[ -s "$PORT_FILE" ]]; then
        break
    fi
    sleep 0.05
done
if [[ ! -s "$PORT_FILE" ]]; then
    cat "$SERVER_LOG" >&2
    echo "e2e_dialog_llm_wire: fake LLM server did not publish a port" >&2
    exit 1
fi
PORT=$(cat "$PORT_FILE")

START_NS=$(date +%s%N)
set +e
DOLL_TRACE=1 DOLL_LLM_API_KEY="$KEY" "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply.wav" \
    --engine mock \
    --turns 1 \
    --once \
    --timeout 60 \
    --llm-url "http://127.0.0.1:${PORT}/v1/chat/completions" \
    --llm-model "$MODEL" \
    2>"$TRACE"
RC=$?
set -e
END_NS=$(date +%s%N)

if [[ $RC -ne 0 ]]; then
    cat "$TRACE" >&2
    cat "$SERVER_LOG" >&2
    echo "e2e_dialog_llm_wire: doll-hub failed rc=$RC" >&2
    exit "$RC"
fi

grep -E '^\[trace\]|^\[dialog\]' "$TRACE" || true
for step in speech_begin asr_final llm_first llm_done tts_first_pcm tts_done turn_archived; do
    if ! grep -qE "(ai|dlg) ${step}" "$TRACE"; then
        echo "e2e_dialog_llm_wire: missing trace step ${step}" >&2
        exit 1
    fi
done

if [[ ! -s "$REPORT" ]]; then
    cat "$SERVER_LOG" >&2
    echo "e2e_dialog_llm_wire: fake LLM upstream received no request" >&2
    exit 1
fi

python3 - "$REPORT" "$MODEL" "$EXPECTED_USER" "$KEY" <<'PY'
import json
import sys

report_path, model, user, key = sys.argv[1:5]
with open(report_path, encoding="utf-8") as source:
    report = json.load(source)

assert report["ok"], report.get("error")
request = report["requests"][0]
assert request["authorization"] == "Bearer " + key, request["authorization"]
assert request["model"] == model, request["model"]
assert request["user"] == user, request["user"]
assert request["path"] == "/v1/chat/completions", request["path"]
print("llm wire ok: authorization/model/user all match")
PY

python3 - "$TRACE" "$EXPECTED_REPLY_BYTES" <<'PY'
import re
import sys

trace_path, expected_bytes = sys.argv[1], int(sys.argv[2])
with open(trace_path, encoding="utf-8", errors="replace") as source:
    trace = source.read()

matches = re.findall(r"dlg turn_archived[^\n]*status=(-?\d+) heard=(\d+) reply=(\d+)", trace)
assert matches, "no turn_archived trace line"
status, heard, reply = map(int, matches[-1])
assert status == 0, f"turn status={status}, expected 0"
assert heard > 0, "ASR heard text is empty"
assert reply == expected_bytes, f"reply bytes={reply}, expected {expected_bytes}"
print(f"llm wire reply ok: heard={heard} reply={reply}")
PY

python3 - "$OUT_DIR/reply.wav" <<'PY'
import math
import struct
import sys
import wave

path = sys.argv[1]
with wave.open(path, "rb") as wav:
    assert wav.getnchannels() == 1
    assert wav.getsampwidth() == 2
    assert wav.getframerate() == 16000
    frames = wav.getnframes()
    raw = wav.readframes(frames)

duration = frames / 16000
assert duration > 0.5, f"expected >0.5s audio, got {duration:.3f}s"
samples = struct.unpack("<%dh" % (len(raw) // 2), raw)
rms = math.sqrt(sum(v * v for v in samples) / len(samples))
assert rms > 300, f"expected non-silent audio, rms={rms:.1f}"
print(f"llm wire wav ok: {duration:.3f}s rms={rms:.1f}")
PY

echo "e2e llm wire total $(( (END_NS - START_NS) / 1000000 )) ms"
