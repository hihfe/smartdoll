#!/usr/bin/env bash
# 组装板端 LLM 反代包：Caddy + Caddyfile + CA + 启动器 + init 示例。
#
# 用法：
#   tools/package_llm_proxy.sh                  # 宿主架构
#   tools/package_llm_proxy.sh --arch aarch64   # RK3568
#   tools/package_llm_proxy.sh --out out/llm-proxy-board
#
# 产物目录：
#   bin/caddy
#   bin/run_llm_proxy.sh
#   Caddyfile
#   ca-certificates.crt
#   etc/init.d/S99doll-llm-proxy
#   etc/llm-proxy.env.example
#   README.md
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ARCH=""
OUT="${DOLL_LLM_PROXY_PACKAGE:-$ROOT/out/llm-proxy-board}"

usage() {
    cat <<'EOF'
usage: tools/package_llm_proxy.sh [--arch x86_64|aarch64] [--out DIR]

env:
  GH_PROXY                  传给 tools/fetch_caddy.sh
  DOLL_CADDY_VERSION        默认取 fetch_caddy.sh 的默认版本
  DOLL_LLM_PROXY_PACKAGE    默认 <repo>/out/llm-proxy-board
EOF
}

fail() {
    echo "package_llm_proxy: $*" >&2
    exit 1
}

while (($#)); do
    case "$1" in
        --arch)
            [[ $# -ge 2 ]] || fail "--arch 缺参数"
            ARCH="$2"
            shift 2
            ;;
        --out)
            [[ $# -ge 2 ]] || fail "--out 缺参数"
            OUT="$2"
            shift 2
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
    *) fail "不支持的架构 $ARCH" ;;
esac

"$ROOT/tools/fetch_caddy.sh" --arch "$ARCH"

CADDY="$ROOT/vendor/caddy/$ARCH/caddy"
CA="$ROOT/data/ca/cacert.pem"
[[ -x "$CADDY" ]] || fail "Caddy 不存在：$CADDY"
[[ -r "$CA" ]] || fail "CA 不存在：$CA"

rm -rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/etc/init.d"
install -m 0755 "$CADDY" "$OUT/bin/caddy"
install -m 0755 "$ROOT/tools/caddy/run_llm_proxy.sh" "$OUT/bin/run_llm_proxy.sh"
install -m 0644 "$ROOT/tools/caddy/Caddyfile" "$OUT/Caddyfile"
install -m 0644 "$CA" "$OUT/ca-certificates.crt"
install -m 0755 "$ROOT/tools/caddy/S99doll-llm-proxy" \
    "$OUT/etc/init.d/S99doll-llm-proxy"
install -m 0600 "$ROOT/tools/caddy/llm-proxy.env.example" \
    "$OUT/etc/llm-proxy.env.example"
install -m 0644 "$ROOT/tools/caddy/README.md" "$OUT/README.md"

if command -v file >/dev/null 2>&1; then
    DESC="$(file -b "$OUT/bin/caddy")"
    case "$ARCH" in
        arm64)
            case "$DESC" in
                *aarch64*|*ARM\ aarch64*) ;;
                *) fail "Caddy 不是 aarch64：$DESC" ;;
            esac
            ;;
        amd64)
            case "$DESC" in
                *x86-64*|*x86_64*) ;;
                *) fail "Caddy 不是 x86-64：$DESC" ;;
            esac
            ;;
    esac
fi

echo "[llm-proxy] 包已生成：$OUT"
find "$OUT" -maxdepth 3 -type f | sort | while IFS= read -r file; do
    printf '  %-48s %8s bytes\n' "$file" "$(wc -c <"$file")"
done
echo
echo "部署：cp -a \"$OUT\" /opt/doll/llm-proxy"
echo "说明：$OUT/README.md"
