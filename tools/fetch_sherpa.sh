#!/usr/bin/env bash
# 下载 sherpa-onnx 动态库（可选测试模型）到 vendor/sherpa。
# 用法：
#   tools/fetch_sherpa.sh [--models] [--tts-model fanchen|aishell3|amy|all]
#
# --models 默认取中文 fanchen-C；aishell3 为回退候选（原生 8 kHz），
# amy 为英文回退。模型目录已被 .gitignore 忽略，不入库。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/vendor/sherpa"
VERSION="1.12.14"
TAG="v${VERSION}"
PROXY="${GH_PROXY-https://gh-proxy.com/}"

DOWNLOAD_MODELS=0
TTS_MODEL="${DOLL_SHERPA_TTS_MODEL:-fanchen}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --models) DOWNLOAD_MODELS=1; shift ;;
        --tts-model)
            TTS_MODEL="${2:?--tts-model 需要参数：fanchen|aishell3|amy|all}"
            shift 2
            ;;
        -h|--help)
            sed -n '2,7p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "未知参数：$1" >&2
            exit 1
            ;;
    esac
done

fetch() {
    local url="$1"
    local out="$2"
    echo "download $url"
    curl -fL --retry 3 --connect-timeout 20 --max-time 900 -o "$out" "${PROXY}${url}"
}

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

if [[ -f "$DEST/lib/libsherpa-onnx-c-api.so" && -f "$DEST/include/sherpa-onnx-c-api.h" ]]; then
    echo "sherpa-onnx ${VERSION} already in ${DEST}（跳过动态库下载）"
else
    ARCHIVE="sherpa-onnx-${TAG}-linux-x64-shared.tar.bz2"
    fetch "https://github.com/k2-fsa/sherpa-onnx/releases/download/${TAG}/${ARCHIVE}" \
          "$TMP/${ARCHIVE}"
    tar xjf "$TMP/${ARCHIVE}" -C "$TMP"

    mkdir -p "$DEST/lib" "$DEST/include"
    cp "$TMP/sherpa-onnx-${TAG}-linux-x64-shared/include/sherpa-onnx/c-api/c-api.h" \
       "$DEST/include/sherpa-onnx-c-api.h"
    cp "$TMP/sherpa-onnx-${TAG}-linux-x64-shared/lib/"*.so "$DEST/lib/"
    echo "installed sherpa-onnx ${VERSION} -> ${DEST}"
fi

if [[ "$DOWNLOAD_MODELS" == "1" ]]; then
    MODELS="$DEST/models"
    mkdir -p "$MODELS"

    ASR_MODEL="sherpa-onnx-paraformer-zh-small-2024-03-09"
    case "$TTS_MODEL" in
        fanchen|vits-zh-hf-fanchen-C) TTS_MODELS=("vits-zh-hf-fanchen-C") ;;
        aishell3|vits-zh-aishell3)    TTS_MODELS=("vits-zh-aishell3") ;;
        amy|vits-piper-en_US-amy-low) TTS_MODELS=("vits-piper-en_US-amy-low") ;;
        all)
            TTS_MODELS=("vits-zh-hf-fanchen-C" "vits-zh-aishell3" "vits-piper-en_US-amy-low")
            ;;
        *)
            echo "未知 --tts-model：$TTS_MODEL（可选 fanchen|aishell3|amy|all）" >&2
            exit 1
            ;;
    esac

    download_model() {
        local kind="$1"
        local name="$2"
        if [[ -d "$MODELS/$name" ]]; then
            echo "exists $MODELS/$name"
            return
        fi
        fetch "https://github.com/k2-fsa/sherpa-onnx/releases/download/${kind}/${name}.tar.bz2" \
              "$TMP/${name}.tar.bz2"
        tar xjf "$TMP/${name}.tar.bz2" -C "$MODELS"
    }

    download_model asr-models "$ASR_MODEL"
    for name in "${TTS_MODELS[@]}"; do
        download_model tts-models "$name"
    done
    echo "models -> ${MODELS}"
fi
