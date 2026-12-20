#!/usr/bin/env bash
# e2e_dialog_mic_hw：真声卡采集冒烟（如 AP-0316 USB：plughw:CARD=audio,DEV=0）。
# 未设置 DOLL_ALSA_CAPTURE_PCM 时以 77 退出（CTest SKIP）。不要求接真实麦克风：
# 只验证声卡采集能打开并读到 PCM（静音/底噪也算），且没有 PCM open/params/start 失败；
# 底噪若偶然触发 mock 对话则正常结束 rc=0，否则等待超时 rc=3，两者都接受。
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}

if [[ -z "${DOLL_ALSA_CAPTURE_PCM:-}" ]]; then
    echo "e2e_dialog_mic_hw: DOLL_ALSA_CAPTURE_PCM not set, skip"
    exit 77
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
TRACE="$OUT_DIR/trace.log"
LOG="$OUT_DIR/doll.log"

START_NS=$(date +%s%N)
set +e
DOLL_TRACE=1 DOLL_LOG_FILE="$LOG" "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply.wav" \
    --pcm-in "$DOLL_ALSA_CAPTURE_PCM" \
    --engine mock \
    --turns 1 \
    --once \
    --timeout 5 \
    2>"$TRACE"
RC=$?
set -e
END_NS=$(date +%s%N)

if [[ $RC -ne 0 && $RC -ne 3 ]]; then
    cat "$TRACE" >&2
    echo "e2e_dialog_mic_hw: expected rc 0 or timeout rc 3, got rc=$RC" >&2
    exit 1
fi

CAPTURE_LINE="$(grep -E 'stio capture' "$TRACE" | tail -1 || true)"
if [[ -z "$CAPTURE_LINE" ]]; then
    cat "$TRACE" >&2
    echo "e2e_dialog_mic_hw: capture trace missing (pcm=$DOLL_ALSA_CAPTURE_PCM)" >&2
    exit 1
fi
BYTES="$(sed -nE 's/.*bytes=([0-9]+).*/\1/p' <<<"$CAPTURE_LINE")"
if [[ -z "$BYTES" || "$BYTES" -le 0 ]]; then
    cat "$TRACE" >&2
    echo "e2e_dialog_mic_hw: capture read no bytes (pcm=$DOLL_ALSA_CAPTURE_PCM)" >&2
    exit 1
fi
if [[ -f "$LOG" ]] && grep -qE 'pcm_open_fail|pcm_params_fail|pcm_start_fail' "$LOG"; then
    cat "$LOG" >&2
    echo "e2e_dialog_mic_hw: ALSA capture setup failed (pcm=$DOLL_ALSA_CAPTURE_PCM)" >&2
    exit 1
fi

echo "e2e mic hw ok: pcm=$DOLL_ALSA_CAPTURE_PCM bytes=$BYTES total $(( (END_NS - START_NS) / 1000000 )) ms"
