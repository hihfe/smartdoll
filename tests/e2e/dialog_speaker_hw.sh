#!/usr/bin/env bash
# e2e_dialog_speaker_hw：真声卡播放冒烟（如 AP-0316 USB：plughw:CARD=AP0316,DEV=0）。
# 未设置 DOLL_ALSA_PLAYBACK_PCM 时以 77 退出（CTest SKIP），不阻塞默认 CI。
set -euo pipefail

HUB=${1:?missing doll-hub path}
OUT_DIR=${2:?missing output dir}

if [[ -z "${DOLL_ALSA_PLAYBACK_PCM:-}" ]]; then
    echo "e2e_dialog_speaker_hw: DOLL_ALSA_PLAYBACK_PCM not set, skip"
    exit 77
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
TRACE="$OUT_DIR/trace.log"

START_NS=$(date +%s%N)
set +e
DOLL_TRACE=1 "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply.wav" \
    --pcm-out "$DOLL_ALSA_PLAYBACK_PCM" \
    --engine mock \
    --turns 1 \
    --once \
    --timeout 60 \
    2>"$TRACE"
RC=$?
set -e
END_NS=$(date +%s%N)

if [[ $RC -ne 0 ]]; then
    cat "$TRACE" >&2
    echo "e2e_dialog_speaker_hw: doll-hub failed rc=$RC pcm=$DOLL_ALSA_PLAYBACK_PCM" >&2
    exit "$RC"
fi

grep -E '^\[trace\]|^\[dialog\]' "$TRACE" || true
for step in speech_begin asr_final llm_first llm_done tts_first_pcm tts_done turn_archived; do
    if ! grep -qE "(ai|dlg) ${step}" "$TRACE"; then
        echo "e2e_dialog_speaker_hw: missing trace step ${step}" >&2
        exit 1
    fi
done
if ! grep -qE "stio playback" "$TRACE"; then
    echo "e2e_dialog_speaker_hw: speaker playback trace missing" >&2
    exit 1
fi
echo "e2e speaker hw ok: pcm=$DOLL_ALSA_PLAYBACK_PCM total $(( (END_NS - START_NS) / 1000000 )) ms"
