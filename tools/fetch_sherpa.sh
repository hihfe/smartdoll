#!/usr/bin/env bash
# 下载 sherpa-onnx 动态库（可选测试模型）到 vendor/sherpa。
# 用法：
#   tools/fetch_sherpa.sh [--models] [--arch x64|aarch64]
#                         [--preset default|lite|all]
#                         [--asr-model paraformer-small|zipformer-zh-en|zipformer-multi-zh|all]
#                         [--tts-model fanchen|aishell3|icefall|piper|matcha|amy|all]
#                         [--kws-model wenetspeech|zipformer-zh-en|<release 名>]
#
# --models 默认取中文 paraformer-small + fanchen-C；--preset lite = zipformer-multi-zh + icefall（轻量中文 VITS，Apache-2.0）。
# 显式 --asr-model / --tts-model（或对应 env）优先于 preset；各模型落独立目录，旧目录保留可切回。
# --arch（env DOLL_SHERPA_ARCH 兜底，默认 x64）只影响动态库：x64 落 lib/，aarch64 落 lib-aarch64/
# （模型与 C API 头与架构无关，aarch64 包不含 include/，头复用已入库的 vendor/sherpa/include/）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/vendor/sherpa"
VERSION="1.12.14"
TAG="v${VERSION}"
PROXY="${GH_PROXY-https://gh-proxy.com/}"

DOWNLOAD_MODELS=0
DOWNLOAD_ASR_TTS=0
PRESET="default"
ARCH="${DOLL_SHERPA_ARCH:-x64}"
ASR_MODEL_NAME="${DOLL_SHERPA_ASR_MODEL:-}"
TTS_MODEL="${DOLL_SHERPA_TTS_MODEL:-}"
KWS_MODEL="${DOLL_SHERPA_KWS_MODEL:-}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --models) DOWNLOAD_MODELS=1; DOWNLOAD_ASR_TTS=1; shift ;;
        --arch)
            ARCH="${2:?--arch 需要参数：x64|aarch64}"
            shift 2
            ;;
        --preset)
            PRESET="${2:?--preset 需要参数：default|lite|all}"
            shift 2
            ;;
        --asr-model)
            ASR_MODEL_NAME="${2:?--asr-model 需要参数：paraformer-small|zipformer-zh-en|zipformer-multi-zh|all}"
            shift 2
            ;;
        --tts-model)
            TTS_MODEL="${2:?--tts-model 需要参数：fanchen|aishell3|icefall|piper|matcha|amy|all}"
            shift 2
            ;;
        --kws-model)
            KWS_MODEL="${2:?--kws-model 需要参数：wenetspeech|zipformer-zh-en|<release 名>}"
            DOWNLOAD_MODELS=1
            shift 2
            ;;
        -h|--help)
            sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "未知参数：$1" >&2
            exit 1
            ;;
    esac
done

case "$PRESET" in
    default) ;;
    lite)
        ASR_MODEL_NAME="${ASR_MODEL_NAME:-zipformer-multi-zh}"
        TTS_MODEL="${TTS_MODEL:-icefall}"
        ;;
    all)
        ASR_MODEL_NAME="${ASR_MODEL_NAME:-all}"
        TTS_MODEL="${TTS_MODEL:-all}"
        ;;
    *)
        echo "未知 --preset：$PRESET（可选 default|lite|all）" >&2
        exit 1
        ;;
esac
ASR_MODEL_NAME="${ASR_MODEL_NAME:-paraformer-small}"
TTS_MODEL="${TTS_MODEL:-fanchen}"

case "$ARCH" in
    x64|aarch64) ;;
    *) echo "未知 --arch：$ARCH（可选 x64|aarch64）" >&2; exit 1 ;;
esac

fetch() {
    local url="$1"
    local out="$2"
    echo "download $url"
    curl -fL --retry 3 --connect-timeout 20 --max-time 900 -o "$out" "${PROXY}${url}"
}

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

case "$ARCH" in
    x64)     LIB_DIR="lib"         ; ARCHIVE="sherpa-onnx-${TAG}-linux-x64-shared.tar.bz2" ;;
    aarch64) LIB_DIR="lib-aarch64" ; ARCHIVE="sherpa-onnx-${TAG}-linux-aarch64-shared-cpu.tar.bz2" ;;
esac
PKG_DIR="${ARCHIVE%.tar.bz2}"

if [[ -f "$DEST/$LIB_DIR/libsherpa-onnx-c-api.so" && -f "$DEST/include/sherpa-onnx-c-api.h" ]]; then
    echo "sherpa-onnx ${VERSION} ($ARCH) already in ${DEST}（跳过动态库下载）"
else
    fetch "https://github.com/k2-fsa/sherpa-onnx/releases/download/${TAG}/${ARCHIVE}" \
          "$TMP/${ARCHIVE}"
    tar xjf "$TMP/${ARCHIVE}" -C "$TMP"

    mkdir -p "$DEST/$LIB_DIR" "$DEST/include"
    # C API 头与架构无关：aarch64 包不含 include/（已核实只有 bin/ 与 lib/），
    # 头复用已入库的 vendor/sherpa/include/sherpa-onnx-c-api.h；x64 包内头覆盖之（幂等）。
    if [[ -f "$TMP/$PKG_DIR/include/sherpa-onnx/c-api/c-api.h" ]]; then
        cp "$TMP/$PKG_DIR/include/sherpa-onnx/c-api/c-api.h" \
           "$DEST/include/sherpa-onnx-c-api.h"
    elif [[ ! -f "$DEST/include/sherpa-onnx-c-api.h" ]]; then
        echo "错误：${ARCH} 包不含 C API 头，且 $DEST/include/sherpa-onnx-c-api.h 不存在（应已入库）" >&2
        exit 1
    fi
    cp "$TMP/$PKG_DIR/lib/"*.so "$DEST/$LIB_DIR/"
    echo "installed sherpa-onnx ${VERSION} ($ARCH) -> ${DEST}/$LIB_DIR"
fi

# aarch64 官方库只要求 GLIBC_2.17 / GLIBCXX_3.4.19，板上 glibc 2.35 直接可跑，无需额外改写。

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

if [[ "$DOWNLOAD_MODELS" == "1" ]]; then
    MODELS="$DEST/models"
    mkdir -p "$MODELS"

    if [[ "$DOWNLOAD_ASR_TTS" == "1" ]]; then
        case "$ASR_MODEL_NAME" in
            paraformer-small|sherpa-onnx-paraformer-zh-small-2024-03-09)
                ASR_MODELS=("sherpa-onnx-paraformer-zh-small-2024-03-09") ;;
            zipformer-zh-en|sherpa-onnx-zipformer-zh-en-2023-11-22)
                ASR_MODELS=("sherpa-onnx-zipformer-zh-en-2023-11-22") ;;
            zipformer-multi-zh|sherpa-onnx-zipformer-multi-zh-hans-2023-9-2)
                ASR_MODELS=("sherpa-onnx-zipformer-multi-zh-hans-2023-9-2") ;;
            all)
                ASR_MODELS=("sherpa-onnx-paraformer-zh-small-2024-03-09"
                            "sherpa-onnx-zipformer-zh-en-2023-11-22"
                            "sherpa-onnx-zipformer-multi-zh-hans-2023-9-2")
                ;;
            *)
                echo "未知 --asr-model：$ASR_MODEL_NAME（可选 paraformer-small|zipformer-zh-en|zipformer-multi-zh|all）" >&2
                exit 1
                ;;
        esac

        case "$TTS_MODEL" in
            fanchen|vits-zh-hf-fanchen-C) TTS_MODELS=("vits-zh-hf-fanchen-C") ;;
            aishell3|vits-zh-aishell3)    TTS_MODELS=("vits-zh-aishell3") ;;
            icefall|vits-icefall-zh-aishell3) TTS_MODELS=("vits-icefall-zh-aishell3") ;;
            piper|vits-piper-zh_CN-xiao_ya-medium-int8) TTS_MODELS=("vits-piper-zh_CN-xiao_ya-medium-int8") ;;
            matcha|matcha-icefall-zh-baker) TTS_MODELS=("matcha-icefall-zh-baker") ;;
            amy|vits-piper-en_US-amy-low) TTS_MODELS=("vits-piper-en_US-amy-low") ;;
            all)
                TTS_MODELS=("vits-zh-hf-fanchen-C" "vits-zh-aishell3" "vits-icefall-zh-aishell3" "vits-piper-en_US-amy-low")
                ;;
            *)
                echo "未知 --tts-model：$TTS_MODEL（可选 fanchen|aishell3|icefall|piper|matcha|amy|all）" >&2
                exit 1
                ;;
        esac

        for name in "${ASR_MODELS[@]}"; do
            download_model asr-models "$name"
        done
        for name in "${TTS_MODELS[@]}"; do
            download_model tts-models "$name"
        done
    fi

    if [[ -n "$KWS_MODEL" ]]; then
        case "$KWS_MODEL" in
            wenetspeech|zipformer|sherpa-onnx-kws-zipformer-wenetspeech-3.3M-2024-01-01)
                KWS_MODELS=("sherpa-onnx-kws-zipformer-wenetspeech-3.3M-2024-01-01")
                ;;
            zipformer-zh-en|sherpa-onnx-kws-zipformer-zh-en-3M-2025-12-20)
                KWS_MODELS=("sherpa-onnx-kws-zipformer-zh-en-3M-2025-12-20")
                ;;
            *)
                KWS_MODELS=("$KWS_MODEL")   # 允许直接给 release 目录名
                ;;
        esac
        for name in "${KWS_MODELS[@]}"; do
            download_model kws-models "$name"
        done
    fi
    echo "models -> ${MODELS}"
fi
