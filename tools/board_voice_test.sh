#!/usr/bin/env bash
# 板端语音自测：耳机/板载麦克风 → 真 ASR → 真 LLM → 真 TTS → 耳机/扬声器。
#
# 常用：
#   tools/board_voice_test.sh --turns 1 --output hp --mic headset
#   tools/board_voice_test.sh --turns 1 --output spk --mic headset
#   tools/board_voice_test.sh --turns 1 --pcm 'plughw:CARD=audio,DEV=0' --mic usb
#   tools/board_voice_test.sh --turns 1 --output both --mic main --gain 2.0
#
# 其余参数固定为板端默认：真引擎、真模型、本地 Caddy 反代、/opt/doll/lib。
set -euo pipefail

DOLL_ROOT="${DOLL_ROOT:-/opt/doll}"
HUB="${DOLL_HUB_BIN:-$DOLL_ROOT/bin/doll-hub}"
ASR_DIR="${DOLL_ASR_DIR:-$DOLL_ROOT/models/sherpa-onnx-paraformer-zh-small-2024-03-09}"
TTS_DIR="${DOLL_TTS_DIR:-$DOLL_ROOT/models/vits-icefall-zh-aishell3}"
INPUT_WAV="${DOLL_TEST_INPUT:-$DOLL_ROOT/hello.wav}"
OUT_WAV="${DOLL_TEST_OUTPUT:-/tmp/doll-voice-test-reply.wav}"
LLM_URL="${DOLL_LLM_URL:-http://127.0.0.1:8080/v1/chat/completions}"
LLM_MODEL="${DOLL_LLM_MODEL:-deepseek-flash}"
LOG_FILE="${DOLL_LOG_FILE:-/tmp/doll-voice-test.log}"
HEALTH_URL="${DOLL_PROXY_HEALTH:-http://127.0.0.1:8080/healthz}"

TURNS=1
OUTPUT=hp
MIC=headset
PCM="${DOLL_ALSA_PCM:-}"
GAIN="${DOLL_ALSA_GAIN:-}"
CAPTURE_GAIN="${DOLL_ALSA_CAPTURE_GAIN:-}"
GAP_MS=6000
TIMEOUT_S=240
BARGE_IN=0
CLEAN=1
CHECK=0

usage() {
    cat <<'EOF'
usage: board_voice_test.sh [options]

options:
  --turns N       对话轮次，默认 1
  --output MODE   输出：hp|headphone（默认）、spk|speaker、both、hp-no-mic
  --mic MODE      麦克风：headset（默认，Hands Free Mic）、main（Main Mic）、usb（BOM AP-0316 声卡 Mic，需配 --pcm）
  --pcm DEV       USB 声卡同一张卡的 capture/playback，如 plughw:CARD=audio,DEV=0
  --gain F        播放软件增益，默认 USB 1.0，板载 4.0
  --capture-gain F 采集软件增益，默认 USB 12.0（6027 实测），板载 2.0
  --gap-ms N      采集回卷前静音，默认 6000
  --timeout S     hub 超时，默认 240
  --barge-in      开启 barge-in（默认关闭，避免扬声器回声打断）
  --no-clean      不清理旧的 doll 子进程
  --check         只检查环境，不启动对话
  --help          显示本帮助

固定默认：真引擎、sherpa 真模型、本地 Caddy 反代、deepseek-flash、/opt/doll/lib。
EOF
}

fail() {
    echo "board_voice_test: $*" >&2
    exit 2
}

need_uint() {
    [[ "$2" =~ ^[1-9][0-9]*$ ]] || fail "$1 必须是正整数：$2"
}

need_gain() {
    [[ "$2" =~ ^[0-9]+([.][0-9]+)?$ ]] || fail "$1 必须是正数：$2"
}

while (($#)); do
    case "$1" in
        --turns)
            [[ $# -ge 2 ]] || fail "--turns 缺参数"
            need_uint "$1" "$2"
            TURNS="$2"
            shift 2
            ;;
        --output)
            [[ $# -ge 2 ]] || fail "--output 缺参数"
            OUTPUT="$2"
            shift 2
            ;;
        --mic)
            [[ $# -ge 2 ]] || fail "--mic 缺参数"
            MIC="$2"
            shift 2
            ;;
        --pcm)
            [[ $# -ge 2 ]] || fail "--pcm 缺参数"
            PCM="$2"
            shift 2
            ;;
        --gain)
            [[ $# -ge 2 ]] || fail "--gain 缺参数"
            need_gain "$1" "$2"
            GAIN="$2"
            shift 2
            ;;
        --capture-gain)
            [[ $# -ge 2 ]] || fail "--capture-gain 缺参数"
            need_gain "$1" "$2"
            CAPTURE_GAIN="$2"
            shift 2
            ;;
        --gap-ms)
            [[ $# -ge 2 ]] || fail "--gap-ms 缺参数"
            need_uint "$1" "$2"
            GAP_MS="$2"
            shift 2
            ;;
        --timeout)
            [[ $# -ge 2 ]] || fail "--timeout 缺参数"
            need_uint "$1" "$2"
            TIMEOUT_S="$2"
            shift 2
            ;;
        --barge-in)
            BARGE_IN=1
            shift
            ;;
        --no-clean)
            CLEAN=0
            shift
            ;;
        --check)
            CHECK=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            usage >&2
            fail "未知参数 $1"
            ;;
    esac
done

case "$OUTPUT" in
    hp|headphone|耳机) PLAYBACK_PATH=HP ;;
    spk|speaker|扬声器) PLAYBACK_PATH=SPK ;;
    both|hp+spk|all) PLAYBACK_PATH=SPK_HP ;;
    hp-no-mic) PLAYBACK_PATH=HP_NO_MIC ;;
    *) fail "--output 只支持 hp|spk|both|hp-no-mic：$OUTPUT" ;;
esac

MIC_IS_USB=0
case "$MIC" in
    headset|耳机麦) CAPTURE_PATH='Hands Free Mic' ;;
    main|板载麦) CAPTURE_PATH='Main Mic' ;;
    usb|bom|声卡麦) CAPTURE_PATH=''; MIC_IS_USB=1 ;;
    *) fail "--mic 只支持 headset|main|usb：$MIC" ;;
esac

if [[ "$MIC_IS_USB" -eq 1 && -z "$PCM" ]]; then
    fail "--mic usb 需要 --pcm（如 plughw:CARD=audio,DEV=0）"
fi

if [[ "$CLEAN" -eq 1 ]]; then
    for process in doll-hub doll-net doll-ai doll-stio doll-dialog doll-txio doll-bionic; do
        pkill -x "$process" 2>/dev/null || true
    done
    sleep 0.3
fi

if [[ -z "$GAIN" ]]; then
    if [[ -n "$PCM" ]]; then
        GAIN=1.0
    else
        GAIN=4.0
    fi
fi

if [[ -z "$CAPTURE_GAIN" && "$MIC_IS_USB" -eq 1 ]]; then
    CAPTURE_GAIN=12.0
fi

if [[ -n "$PCM" && -z "${DOLL_ALSA_CARD:-}" ]]; then
    if [[ "$PCM" =~ CARD=([^,]+) ]]; then
        DOLL_ALSA_CARD="CARD=${BASH_REMATCH[1]}"
    elif [[ "$PCM" =~ ^(plughw|hw):([0-9]+) ]]; then
        DOLL_ALSA_CARD="hw:${BASH_REMATCH[2]}"
    else
        DOLL_ALSA_CARD="hw:0"
    fi
fi

export LD_LIBRARY_PATH="$DOLL_ROOT/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export DOLL_ALSA_CARD="${DOLL_ALSA_CARD:-hw:0}"
export DOLL_ALSA_PLAYBACK_PATH="$PLAYBACK_PATH"
export DOLL_ALSA_CAPTURE_PATH="$CAPTURE_PATH"
export DOLL_ALSA_GAIN="$GAIN"
if [[ -n "$CAPTURE_GAIN" ]]; then
    export DOLL_ALSA_CAPTURE_GAIN="$CAPTURE_GAIN"
fi
export DOLL_TRACE="${DOLL_TRACE:-1}"
export DOLL_LOG_FILE="$LOG_FILE"
unset DOLL_LLM_API_KEY 2>/dev/null || true

check_env() {
    [[ -x "$HUB" ]] || fail "找不到可执行文件：$HUB"
    for child in doll-ai doll-net doll-stio doll-dialog doll-txio doll-bionic; do
        [[ -x "$DOLL_ROOT/bin/$child" ]] || fail "缺少子进程：$DOLL_ROOT/bin/$child"
    done
    [[ -f "$INPUT_WAV" ]] || fail "缺少输入 WAV：$INPUT_WAV"
    [[ -d "$ASR_DIR" ]] || fail "缺少 ASR 模型目录：$ASR_DIR"
    [[ -d "$TTS_DIR" ]] || fail "缺少 TTS 模型目录：$TTS_DIR"
    command -v wget >/dev/null 2>&1 || fail "缺少 wget"
    if ! wget -q -O - "$HEALTH_URL" 2>/dev/null | grep -q '^ok$'; then
        fail "反代未就绪：$HEALTH_URL（先 /etc/init.d/S99doll-llm-proxy start）"
    fi
}

check_env

echo "== board voice test =="
echo "turns=$TURNS output=$OUTPUT ($PLAYBACK_PATH) mic=$MIC (${CAPTURE_PATH:-usb-card})"
echo "pcm=${PCM:-default} card=$DOLL_ALSA_CARD"
echo "gain=$GAIN capture_gain=${CAPTURE_GAIN:-2.0} gap_ms=$GAP_MS timeout_s=$TIMEOUT_S barge_in=$BARGE_IN"
echo "asr=$ASR_DIR"
echo "tts=$TTS_DIR"
echo "llm=$LLM_URL model=$LLM_MODEL"
echo "log=$LOG_FILE"

if [[ "$CHECK" -eq 1 ]]; then
    echo "check OK"
    exit 0
fi

ARGS=(
    --in "$INPUT_WAV"
    --out "$OUT_WAV"
    --engine real
    --turns "$TURNS"
    --once
    --timeout "$TIMEOUT_S"
    --capture-gap-ms "$GAP_MS"
    --asr-dir "$ASR_DIR"
    --tts-dir "$TTS_DIR"
    --llm-url "$LLM_URL"
    --llm-model "$LLM_MODEL"
)
if [[ -n "$PCM" ]]; then
    ARGS+=(--pcm-in "$PCM" --pcm-out "$PCM")
else
    ARGS+=(--alsa)
fi
if [[ "$BARGE_IN" -eq 0 ]]; then
    ARGS+=(--no-barge-in)
fi

echo "启动后等模型加载完成（约 70 秒），再对着麦克风说话。"
set +e
"$HUB" "${ARGS[@]}"
RC=$?
set -e
echo "doll-hub exit=$RC"
exit "$RC"
