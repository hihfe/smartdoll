#!/usr/bin/env bash
# 拉取并校验板端/宿主用的 Caddy 静态二进制（默认 v2.11.9）。
#
# 用法：
#   tools/fetch_caddy.sh                 # 按宿主架构取到 vendor/caddy/<arch>/caddy
#   tools/fetch_caddy.sh --arch aarch64  # RK3568 交叉包
#   tools/fetch_caddy.sh --version 2.11.9 --force
#
# 产物：
#   vendor/caddy/<amd64|arm64>/caddy
#   vendor/caddy/cache/caddy_<version>_linux_<arch>.tar.gz
#
# 默认直连 GitHub；受限网络可显式给镜像前缀：
#   GH_PROXY=https://gh-proxy.com/ tools/fetch_caddy.sh --arch aarch64
# 未知版本必须显式给 DOLL_CADDY_SHA256，避免无校验落二进制。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="${DOLL_CADDY_VERSION:-2.11.9}"
ARCH=""
DEST="${DOLL_CADDY_DIR:-$ROOT/vendor/caddy}"
PROXY="${GH_PROXY:-}"
FORCE=0

usage() {
    cat <<'EOF'
usage: tools/fetch_caddy.sh [--arch x86_64|aarch64] [--version X.Y.Z] [--dest DIR] [--force]

env:
  GH_PROXY           可选下载前缀（如 https://gh-proxy.com/）；默认直连 GitHub
  DOLL_CADDY_VERSION 默认 2.11.9
  DOLL_CADDY_SHA256  未知版本的 sha256（已知 2.11.9 内置）
  DOLL_CADDY_DIR     产物根，默认 <repo>/vendor/caddy
EOF
}

fail() {
    echo "fetch_caddy: $*" >&2
    exit 1
}

while (($#)); do
    case "$1" in
        --arch)
            [[ $# -ge 2 ]] || fail "--arch 缺参数"
            ARCH="$2"
            shift 2
            ;;
        --version)
            [[ $# -ge 2 ]] || fail "--version 缺参数"
            VERSION="$2"
            shift 2
            ;;
        --dest)
            [[ $# -ge 2 ]] || fail "--dest 缺参数"
            DEST="$2"
            shift 2
            ;;
        --force)
            FORCE=1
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

if [[ -z "$ARCH" ]]; then
    case "$(uname -m)" in
        x86_64|amd64) ARCH=amd64 ;;
        aarch64|arm64) ARCH=arm64 ;;
        *) fail "不支持的宿主架构 $(uname -m)，请显式给 --arch" ;;
    esac
fi
case "$ARCH" in
    x86_64|amd64) ARCH=amd64 ;;
    aarch64|arm64) ARCH=arm64 ;;
    *) fail "不支持的架构 $ARCH（只支持 x86_64/amd64 与 aarch64/arm64）" ;;
esac

case "$VERSION:$ARCH" in
    2.11.9:amd64)
        SHA256="5b8cb7faf8726a2028ad96a66e54e6e81e8f361bc6175e5d22bbd997cc5177fb"
        ;;
    2.11.9:arm64)
        SHA256="5e377cff994fc9362a6fcf695c53f226cfca3a3ef85bd3a3687cf252d6310165"
        ;;
    *)
        SHA256="${DOLL_CADDY_SHA256:-}"
        [[ -n "$SHA256" ]] || fail "版本 $VERSION/$ARCH 没有内置校验和，请设置 DOLL_CADDY_SHA256"
        ;;
esac

ASSET="caddy_${VERSION}_linux_${ARCH}.tar.gz"
CACHE="$DEST/cache"
TARBALL="$CACHE/$ASSET"
OUT="$DEST/$ARCH/caddy"
URL="https://github.com/caddyserver/caddy/releases/download/v${VERSION}/${ASSET}"
FETCH_URL="${PROXY}${URL}"

if [[ -x "$OUT" && "$FORCE" -ne 1 ]]; then
    echo "[caddy] 已存在：$OUT"
    exit 0
fi

mkdir -p "$CACHE" "$(dirname "$OUT")"

check_tarball() {
    [[ -f "$TARBALL" ]] || return 1
    (cd "$CACHE" && printf '%s  %s\n' "$SHA256" "$ASSET" | sha256sum -c - >/dev/null 2>&1)
}

if ! check_tarball; then
    rm -f "$TARBALL"
    echo "[caddy] 下载 $FETCH_URL"
    if ! curl -fL --retry 5 --retry-delay 2 --retry-all-errors --connect-timeout 20 \
        --max-time 300 -C - -o "$TARBALL" "$FETCH_URL"; then
        rm -f "$TARBALL"
        fail "下载失败；可重试，或设 GH_PROXY=https://gh-proxy.com/ 走镜像"
    fi
fi

(cd "$CACHE" && printf '%s  %s\n' "$SHA256" "$ASSET" | sha256sum -c -)

TMP="$(mktemp -d "$DEST/.extract.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
tar -xzf "$TARBALL" -C "$TMP" caddy
install -m 0755 "$TMP/caddy" "$OUT"

echo "[caddy] 完成：$OUT"
if command -v file >/dev/null 2>&1; then
    file "$OUT"
fi
case "$(uname -m)" in
    x86_64|amd64)
        if [[ "$ARCH" == amd64 ]]; then
            "$OUT" version
        fi
        ;;
    aarch64|arm64)
        if [[ "$ARCH" == arm64 ]]; then
            "$OUT" version
        fi
        ;;
esac
