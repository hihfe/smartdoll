#!/usr/bin/env bash
# e2e_dialog_speaker：已有 WAV → ASR(mock) → 真实 HTTP/SSE LLM → TTS(mock) → 05 ALSA 播放。
# 用 ALSA file 插件承接 --pcm-out，走真实 stio/ALSA 分支，不碰实体声卡；校验落盘 PCM 时长/幅度/不削波。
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
SPEAKER_RAW="$OUT_DIR/speaker.raw"
# >100 字：mock TTS 100ms/字 → 音频 >10s，校验长回复整段 PCM 字节数不被截断。
REPLY="你好呀，小玩偶～我是小希。这个名字真可爱，感觉你像是一个会陪人说话、给人带来温暖的小家伙呢。有什么想聊的，或者想让我帮你做点什么吗？我会好好照顾你的～今天天气不错，我们可以一起聊聊天，也可以一起听听音乐，或者安静地待一会儿。"
EXPECTED_USER="介绍一下自己"
KEY="speaker-test-key"
MODEL="speaker-test-model"

EXPECTED_BYTES=$(python3 - "$REPLY" <<'PY'
import sys

chars = len(sys.argv[1])
# ai_main mock TTS: 16000 Hz / mono / 16-bit / 100 ms per codepoint
print(chars * 16000 * 100 // 1000 * 2)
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
    echo "e2e_dialog_speaker: fake LLM server did not publish a port" >&2
    exit 1
fi
PORT=$(cat "$PORT_FILE")

START_NS=$(date +%s%N)
unset DOLL_ALSA_GAIN
set +e
DOLL_TRACE=1 DOLL_LLM_API_KEY="$KEY" "$HUB" \
    --in data/hello.wav \
    --out "$OUT_DIR/reply.wav" \
    --pcm-out "file:$SPEAKER_RAW" \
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
    echo "e2e_dialog_speaker: doll-hub failed rc=$RC" >&2
    exit "$RC"
fi

grep -E '^\[trace\]|^\[dialog\]' "$TRACE" || true
for step in speech_begin asr_final llm_first llm_done tts_first_pcm tts_done turn_archived; do
    if ! grep -qE "(ai|dlg) ${step}" "$TRACE"; then
        echo "e2e_dialog_speaker: missing trace step ${step}" >&2
        exit 1
    fi
done
if ! grep -qE "stio playback" "$TRACE"; then
    echo "e2e_dialog_speaker: speaker playback trace missing" >&2
    exit 1
fi

if [[ ! -s "$REPORT" ]]; then
    cat "$SERVER_LOG" >&2
    echo "e2e_dialog_speaker: fake LLM upstream received no request" >&2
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
print("speaker llm wire ok")
PY

if [[ ! -s "$SPEAKER_RAW" ]]; then
    echo "e2e_dialog_speaker: ALSA playback sink is missing or empty: $SPEAKER_RAW" >&2
    exit 1
fi

python3 - "$SPEAKER_RAW" "$EXPECTED_BYTES" <<'PY'
import math
import struct
import sys

path, expected_bytes = sys.argv[1], int(sys.argv[2])
with open(path, "rb") as source:
    raw = source.read()

assert len(raw) == expected_bytes, f"speaker PCM bytes={len(raw)}, expected={expected_bytes}"
assert len(raw) % 2 == 0, f"speaker PCM not 16-bit aligned: {len(raw)}"
samples = struct.unpack("<%dh" % (len(raw) // 2), raw)
peak = max(abs(v) for v in samples)
rms = math.sqrt(sum(v * v for v in samples) / len(samples))
# mock TTS 输出 ±8000 正弦；默认增益 1.0 时 RMS≈5657、峰值≈8000，
# 旧默认 8 倍软件增益会削波到 ±32767，必须拦住。
assert 4000 < rms < 8000, f"speaker PCM rms={rms:.1f}, expected 4000..8000"
assert peak < 16000, f"speaker PCM clipped, peak={peak}"
print(f"speaker PCM ok: bytes={len(raw)} rms={rms:.1f} peak={peak}")
PY

echo "e2e speaker total $(( (END_NS - START_NS) / 1000000 )) ms"
