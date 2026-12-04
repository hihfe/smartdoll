#!/usr/bin/env bash
# e2e_dialog_llm_real：真 LLM 冒烟。环境不齐时以 77 退出（CTest SKIP）。
# 默认同时跑真 sherpa ASR/TTS；DOLL_E2E_ENGINE=mock 可只隔离验证 LLM。
# LLM 地址：DOLL_LLM_URL 直接指定；或给 DOLL_LLM_UPSTREAM 让脚本自动拉起本地反代。
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)

ENGINE=${DOLL_E2E_ENGINE:-real}
MODEL=${DOLL_LLM_MODEL:-deepseek-chat}
GAP_MS=${DOLL_CAPTURE_GAP_MS:-30000}
TIMEOUT_S=${DOLL_E2E_TIMEOUT:-240}
LLM_URL=${DOLL_LLM_URL:-}
PROXY_PID=""

cleanup() {
    if [[ -n "$PROXY_PID" ]]; then
        kill "$PROXY_PID" 2>/dev/null || true
        wait "$PROXY_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

if [[ "$ENGINE" != "real" && "$ENGINE" != "mock" ]]; then
    echo "e2e_dialog_llm_real: invalid DOLL_E2E_ENGINE=$ENGINE" >&2
    exit 1
fi
if [[ "$ENGINE" == "real" && ( -z "${DOLL_SHERPA_ASR_DIR:-}" || -z "${DOLL_SHERPA_TTS_DIR:-}" ) ]]; then
    echo "e2e_dialog_llm_real: DOLL_SHERPA_ASR_DIR / DOLL_SHERPA_TTS_DIR not set, skip" >&2
    exit 77
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
cd "$ROOT"

if [[ -z "$LLM_URL" ]]; then
    if [[ -z "${DOLL_LLM_UPSTREAM:-}" ]]; then
        echo "e2e_dialog_llm_real: DOLL_LLM_URL / DOLL_LLM_UPSTREAM not set, skip" >&2
        exit 77
    fi
    PROXY_PORT=$(python3 - <<'PY'
import socket

probe = socket.socket()
probe.bind(("127.0.0.1", 0))
print(probe.getsockname()[1])
probe.close()
PY
)
    python3 tools/llm_proxy.py --port "$PROXY_PORT" --upstream "$DOLL_LLM_UPSTREAM" \
        2>"$OUT_DIR/proxy.log" &
    PROXY_PID=$!
    LLM_URL="http://127.0.0.1:${PROXY_PORT}/v1/chat/completions"
    PROXY_READY=0
    for _ in $(seq 1 100); do
        if ! kill -0 "$PROXY_PID" 2>/dev/null; then
            cat "$OUT_DIR/proxy.log" >&2
            echo "e2e_dialog_llm_real: LLM proxy exited early" >&2
            exit 1
        fi
        if python3 - "$PROXY_PORT" <<'PY'
import socket
import sys

probe = socket.socket()
probe.settimeout(0.1)
sys.exit(0 if probe.connect_ex(("127.0.0.1", int(sys.argv[1]))) == 0 else 1)
PY
        then
            PROXY_READY=1
            break
        fi
        sleep 0.05
    done
    if [[ "$PROXY_READY" -ne 1 ]]; then
        cat "$OUT_DIR/proxy.log" >&2
        echo "e2e_dialog_llm_real: LLM proxy did not become reachable" >&2
        exit 1
    fi
fi

ASR_ARGS=()
STEPS=(speech_begin asr_final llm_first llm_done tts_request tts_begin tts_first_pcm tts_done turn_archived)
if [[ "$ENGINE" == "real" ]]; then
    ASR_ARGS=(--asr-dir "$DOLL_SHERPA_ASR_DIR" --tts-dir "$DOLL_SHERPA_TTS_DIR")
    STEPS+=(asr_ready tts_ready)
fi

TRACE="$OUT_DIR/trace.log"
echo "e2e_dialog_llm_real: engine=$ENGINE llm=$LLM_URL model=$MODEL"
START_NS=$(date +%s%N)
set +e
DOLL_TRACE=1 "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply-real.wav" \
    --engine "$ENGINE" \
    --turns 1 \
    --once \
    --timeout "$TIMEOUT_S" \
    --capture-gap-ms "$GAP_MS" \
    "${ASR_ARGS[@]}" \
    --llm-url "$LLM_URL" \
    --llm-model "$MODEL" \
    2>"$TRACE"
RC=$?
set -e
END_NS=$(date +%s%N)

if [[ $RC -ne 0 ]]; then
    cat "$TRACE" >&2
    if [[ -f "$OUT_DIR/proxy.log" ]]; then
        cat "$OUT_DIR/proxy.log" >&2
    fi
    echo "e2e_dialog_llm_real: doll-hub failed rc=$RC" >&2
    exit "$RC"
fi

grep -E '^\[trace\]|^\[dialog\]' "$TRACE" || true
for step in "${STEPS[@]}"; do
    if ! grep -qE "(ai|dlg) ${step}" "$TRACE"; then
        echo "e2e_dialog_llm_real: missing trace step ${step}" >&2
        exit 1
    fi
done

python3 - "$TRACE" <<'PY'
import re
import sys

trace_path = sys.argv[1]
with open(trace_path, encoding="utf-8", errors="replace") as source:
    trace = source.read()

matches = re.findall(r"dlg turn_archived[^\n]*status=(-?\d+) heard=(\d+) reply=(\d+)", trace)
assert matches, "no turn_archived trace line"
status, heard, reply = map(int, matches[-1])
assert status == 0, f"turn status={status}, expected 0 (LLM fallback or error)"
assert heard > 0, "ASR heard text is empty"
assert reply > 0, "LLM reply is empty"
print(f"llm real ok: heard={heard} reply={reply}")
PY

python3 - "$OUT_DIR/reply-real.wav" <<'PY'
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
print(f"llm real wav ok: {duration:.3f}s rms={rms:.1f}")
PY

echo "e2e llm real total $(( (END_NS - START_NS) / 1000000 )) ms"
