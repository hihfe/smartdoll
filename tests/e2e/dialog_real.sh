#!/usr/bin/env bash
# e2e_dialog_real：真 sherpa-onnx ASR/TTS 一轮冒烟。
# 未设置 DOLL_SHERPA_ASR_DIR / DOLL_SHERPA_TTS_DIR 时以 77 退出（CTest SKIP）。
# 设置但模型/库不可用时按失败处理。DOLL_TRACE=1 输出关键步骤计时并校验其存在。
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}

if [[ -z "${DOLL_SHERPA_ASR_DIR:-}" || -z "${DOLL_SHERPA_TTS_DIR:-}" ]]; then
    echo "e2e_dialog_real: DOLL_SHERPA_ASR_DIR / DOLL_SHERPA_TTS_DIR not set, skip"
    exit 77
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
TRACE="$OUT_DIR/trace.log"

LLM_ARGS=()
if [[ -n "${DOLL_LLM_URL:-}" ]]; then
    LLM_ARGS+=(--llm-url "$DOLL_LLM_URL")
    if [[ -n "${DOLL_LLM_MODEL:-}" ]]; then
        LLM_ARGS+=(--llm-model "$DOLL_LLM_MODEL")
    fi
fi

# 真 LLM 回复通常比 mock 长；采集回卷间隔要大于 TTS 合成/播放时长，
# 否则 WAV 壳会再次触发 SpeechBegin，被当成 barge-in 打断本轮。
GAP_MS=${DOLL_CAPTURE_GAP_MS:-30000}

START_NS=$(date +%s%N)
set +e
DOLL_TRACE=1 "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply-real.wav" \
    --engine real \
    --turns 1 \
    --once \
    --timeout 120 \
    --capture-gap-ms "$GAP_MS" \
    --asr-dir "$DOLL_SHERPA_ASR_DIR" \
    --tts-dir "$DOLL_SHERPA_TTS_DIR" \
    "${LLM_ARGS[@]}" \
    2>"$TRACE"
RC=$?
set -e
END_NS=$(date +%s%N)

if [[ $RC -ne 0 ]]; then
    cat "$TRACE"
    echo "e2e_dialog_real: doll-hub failed rc=$RC" >&2
    exit "$RC"
fi
grep -E '^\[trace\]|^\[dialog\]' "$TRACE" || true
for step in asr_ready tts_ready speech_begin asr_final llm_first tts_request tts_begin tts_first_pcm tts_done turn_archived; do
    if ! grep -qE "(ai|dlg) ${step}" "$TRACE"; then
        echo "e2e_dialog_real: missing trace step ${step}" >&2
        exit 1
    fi
done

# 只有显式给了 DOLL_LLM_URL 才是真 LLM；否则 hub 让 03 回脚本 SSE，避免把 mock 当成真链路。
if [[ -n "${DOLL_LLM_URL:-}" ]]; then
    if ! grep -qE "dlg llm_done" "$TRACE"; then
        echo "e2e_dialog_real: missing trace step llm_done for real LLM" >&2
        exit 1
    fi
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
print(f"e2e real llm ok: heard={heard} reply={reply}")
PY
else
    echo "e2e_dialog_real: LLM=mock (DOLL_LLM_URL not set)"
fi

echo "e2e real total $(( (END_NS - START_NS) / 1000000 )) ms"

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
print(f"e2e real ok: {duration:.3f}s rms={rms:.1f}")
PY
