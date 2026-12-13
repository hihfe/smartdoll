#!/usr/bin/env bash
# 板上 ASR/TTS 基准（RK3568 / aarch64）：
#   一条命令出表——模型加载耗时、每条 WAV 的解码耗时与 RTF、TTS 首块/总耗时、峰值 RSS，
#   并按默认预算判定 PASS/FAIL（RTF ≤ 1.0，TTS 首块 ≤ 1500ms，RSS ≤ 600MB）。
#   预算只在 aarch64 板上判定；x64 开发机只出读数，不判 PASS/FAIL。
#
# 用法：
#   tools/bench_sherpa.sh [--asr-dir <dir>] [--asr-type auto|paraformer|transducer|zipformer_ctc]
#                         [--tts-dir <dir>] [--tts-text <text>]
#                         [--bin <doll-asr-bench>] [--wav-dir <dir>] [wav...]
#
#   --bin 缺省自动找 build-arm64/tools 或 build/tools 下的 doll-asr-bench。
#   --wav-dir 缺省 tools/test_wavs/，无该目录时退回 data/（至少 hello.wav）。
#   env：DOLL_SHERPA_ASR_DIR / DOLL_SHERPA_ASR_TYPE / DOLL_SHERPA_TTS_DIR（与 doll-ai 同款兜底），
#        RTF_MAX（默认 1.0）、TTS_FIRST_MAX_MS（默认 1500）、RSS_MAX_MB（默认 600）可覆写预算。
#        DOLL_SHERPA_ASR_THREADS / DOLL_SHERPA_TTS_THREADS（ASR 默认 1；TTS 默认 min(4, 核数)）。
#   注：RK3568 实测 icefall TTS 首块 1.91s（1 线程）/ 0.97s（4 线程），已进 1.5s 预算。
#
# 板上示例：
#   DOLL_SHERPA_ASR_DIR=vendor/sherpa/models/sherpa-onnx-zipformer-multi-zh-hans-2023-9-2 \
#       tools/bench_sherpa.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASR_DIR="${DOLL_SHERPA_ASR_DIR:-}"
ASR_TYPE="${DOLL_SHERPA_ASR_TYPE:-auto}"
BIN=""
WAV_DIR=""
WAVS=()
TTS_DIR="${DOLL_SHERPA_TTS_DIR:-}"
TTS_TEXT="你好"
RTF_MAX="${RTF_MAX:-1.0}"
TTS_FIRST_MAX_MS="${TTS_FIRST_MAX_MS:-1500}"
RSS_MAX_MB="${RSS_MAX_MB:-600}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --asr-dir)   ASR_DIR="${2:?--asr-dir 需要参数}"; shift 2 ;;
        --asr-type)  ASR_TYPE="${2:?--asr-type 需要参数}"; shift 2 ;;
        --tts-dir)   TTS_DIR="${2:?--tts-dir 需要参数}"; shift 2 ;;
        --tts-text)  TTS_TEXT="${2:?--tts-text 需要参数}"; shift 2 ;;
        --bin)       BIN="${2:?--bin 需要参数}"; shift 2 ;;
        --wav-dir)   WAV_DIR="${2:?--wav-dir 需要参数}"; shift 2 ;;
        -h|--help)   sed -n '2,24p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*)          echo "未知参数：$1" >&2; exit 2 ;;
        *)           WAVS+=("$1"); shift ;;
    esac
done

if [[ -z "$ASR_DIR" ]]; then
    echo "错误：未指定 ASR 模型目录（--asr-dir 或 DOLL_SHERPA_ASR_DIR）" >&2
    echo "  获取：tools/fetch_sherpa.sh --models --preset lite" >&2
    exit 2
fi
if [[ ! -d "$ASR_DIR" ]]; then
    echo "错误：ASR 模型目录不存在：$ASR_DIR" >&2
    exit 2
fi

if [[ -z "$BIN" ]]; then
    # 按宿主架构选：aarch64 板优先 build-arm64，x64 开发机优先 build。
    case "$(uname -m)" in
        aarch64|arm*) CANDS=("$ROOT/build-arm64/tools/doll-asr-bench" "$ROOT/build/tools/doll-asr-bench") ;;
        *)            CANDS=("$ROOT/build/tools/doll-asr-bench" "$ROOT/build-arm64/tools/doll-asr-bench") ;;
    esac
    for cand in "${CANDS[@]}"; do
        if [[ -x "$cand" ]]; then BIN="$cand"; break; fi
    done
fi
if [[ -z "$BIN" || ! -x "$BIN" ]]; then
    echo "错误：找不到 doll-asr-bench（先构建，或 --bin 指定）" >&2
    exit 2
fi

if [[ ${#WAVS[@]} -eq 0 ]]; then
    if [[ -z "$WAV_DIR" ]]; then
        if [[ -d "$ROOT/tools/test_wavs" ]]; then
            WAV_DIR="$ROOT/tools/test_wavs"
        else
            WAV_DIR="$ROOT/data"
        fi
    fi
    while IFS= read -r -d '' wav; do WAVS+=("$wav"); done \
        < <(find "$WAV_DIR" -maxdepth 1 -name '*.wav' -print0 | sort -z)
fi
if [[ ${#WAVS[@]} -eq 0 && -z "$TTS_DIR" ]]; then
    echo "错误：没有可测 WAV（--wav-dir 或位置参数指定）" >&2
    exit 2
fi
if [[ -n "$TTS_DIR" && ! -d "$TTS_DIR" ]]; then
    echo "错误：TTS 模型目录不存在：$TTS_DIR" >&2
    exit 2
fi

echo "binary   = $BIN"
echo "asr_dir  = $ASR_DIR"
echo "asr_type = $ASR_TYPE"
[[ -n "$TTS_DIR" ]] && echo "tts_dir  = $TTS_DIR（text=$TTS_TEXT）"
echo "wavs     = ${#WAVS[@]} 个"
echo

BENCH_ARGS=(--asr-dir "$ASR_DIR" --asr-type "$ASR_TYPE")
[[ -n "$TTS_DIR" ]] && BENCH_ARGS+=(--tts-dir "$TTS_DIR" --tts-text "$TTS_TEXT")
(( ${#WAVS[@]} )) && BENCH_ARGS+=("${WAVS[@]}")

OUT="$("$BIN" "${BENCH_ARGS[@]}")" || {
    printf '%s\n' "$OUT"
    echo "基准执行失败" >&2
    exit 1
}
printf '%s\n' "$OUT"
echo

tbl() {
    awk -F'[= ]' -v k="$1" '{ for (i = 1; i <= NF; i++) if ($i == k) { print $(i + 1); exit } }' <<<"$OUT"
}
LOAD_MS="$(tbl load_ms)"
RSS_KB="$(tbl peak_rss_kb)"

printf '%s\n' "$OUT" | awk -F'[= ]' '
    $1 == "wav" {
        n++;
        for (i = 1; i <= NF; i++) {
            if ($i == "dur_s")     dur = $(i + 1);
            if ($i == "decode_ms") dec = $(i + 1);
            if ($i == "rtf")       rtf = $(i + 1);
        }
        if (rtf > max_rtf) max_rtf = rtf;
        sum_rtf += rtf;
    }
    END {
        if (n == 0) exit 0;
        printf "RTF   平均 %.3f  最大 %.3f  （%d 条 WAV）\n", sum_rtf / n, max_rtf, n;
    }' || true

echo "模型加载 ${LOAD_MS} ms · 峰值 RSS $((RSS_KB / 1024)) MB"
echo

HAS_ASR=0
(( ${#WAVS[@]} )) && HAS_ASR=1
MAX_RTF="$(printf '%s\n' "$OUT" | awk -F'[= ]' '$1 == "wav" {
    for (i = 1; i <= NF; i++) if ($i == "rtf" && $(i + 1) > m) m = $(i + 1)
} END { print m + 0 }')"
TTS_FIRST="$(tbl tts_first_block_ms)"
TTS_TOTAL="$(tbl tts_total_ms)"

# 预算只对 aarch64 板生效（以板上实测为准）；x64 开发机只出读数。
if [[ "$(uname -m)" != "aarch64" && "$(uname -m)" != arm* ]]; then
    printf '读数已出（x64 开发机，不做判定；板上用 build-arm64 的二进制重跑）\n'
    exit 0
fi

rc=0
if (( HAS_ASR )); then
    if awk -v v="$MAX_RTF" -v lim="$RTF_MAX" 'BEGIN { exit !(v <= lim) }'; then
        printf 'PASS  RTF 最大 %.3f ≤ %s（预算①：目标 ≤0.7）\n' "$MAX_RTF" "$RTF_MAX"
    else
        printf 'FAIL  RTF 最大 %.3f > %s（预算①）\n' "$MAX_RTF" "$RTF_MAX"
        rc=1
    fi
fi
if [[ -n "$TTS_FIRST" ]]; then
    if (( TTS_FIRST <= TTS_FIRST_MAX_MS )); then
        printf 'PASS  TTS 首块 %d ms ≤ %d ms（预算②；整段 %s ms）\n' \
            "$TTS_FIRST" "$TTS_FIRST_MAX_MS" "$TTS_TOTAL"
    else
        printf 'FAIL  TTS 首块 %d ms > %d ms（预算②；整段 %s ms）\n' \
            "$TTS_FIRST" "$TTS_FIRST_MAX_MS" "$TTS_TOTAL"
        rc=1
    fi
fi
RSS_MB=$((RSS_KB / 1024))
if (( RSS_MB <= RSS_MAX_MB )); then
    printf 'PASS  峰值 RSS %d MB ≤ %d MB（预算③）\n' "$RSS_MB" "$RSS_MAX_MB"
else
    printf 'FAIL  峰值 RSS %d MB > %d MB（预算③）\n' "$RSS_MB" "$RSS_MAX_MB"
    rc=1
fi
exit "$rc"
