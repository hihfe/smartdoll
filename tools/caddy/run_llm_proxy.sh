#!/usr/bin/env bash
# 板端 LLM 反代启动器：校验配置、注入 key/CA，然后守护 Caddy。
#
# 源码树用法：
#   DOLL_LLM_API_KEY=sk-... tools/caddy/run_llm_proxy.sh
# 板端包用法：
#   cp -a out/llm-proxy-board /opt/doll/llm-proxy
#   DOLL_LLM_API_KEY=sk-... /opt/doll/llm-proxy/bin/run_llm_proxy.sh
#
# 关键约束：key 只留在本进程环境；doll-hub / doll-ai 不要再设置
# DOLL_LLM_API_KEY，否则 hub 会把完整 environ 透传给所有子进程。
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [[ -f "$HERE/../Caddyfile" && -f "$HERE/../ca-certificates.crt" ]]; then
    ROOT="$(cd "$HERE/.." && pwd)"
    CONFIG="${DOLL_LLM_PROXY_CONFIG:-$ROOT/Caddyfile}"
    CA_FILE="${DOLL_LLM_CA_FILE:-$ROOT/ca-certificates.crt}"
    CADDY_DEFAULT="$HERE/caddy"
else
    REPO_ROOT="$(cd "$HERE/../.." && pwd)"
    CONFIG="${DOLL_LLM_PROXY_CONFIG:-$HERE/Caddyfile}"
    CA_FILE="${DOLL_LLM_CA_FILE:-$REPO_ROOT/data/ca/cacert.pem}"
    case "$(uname -m)" in
        x86_64|amd64) CADDY_ARCH=amd64 ;;
        aarch64|arm64) CADDY_ARCH=arm64 ;;
        *) CADDY_ARCH="" ;;
    esac
    CADDY_DEFAULT="$REPO_ROOT/vendor/caddy/$CADDY_ARCH/caddy"
fi

UPSTREAM="${DOLL_LLM_UPSTREAM:-https://api.deepseek.com}"
case "$UPSTREAM" in
    https://*) ;;
    *)
        echo "[llm-proxy] DOLL_LLM_UPSTREAM 必须是 https:// URL：$UPSTREAM" >&2
        exit 2
        ;;
esac

UPSTREAM_NO_SCHEME="${UPSTREAM#https://}"
UPSTREAM_AUTHORITY="${UPSTREAM_NO_SCHEME%%/*}"
UPSTREAM_HOST="${UPSTREAM_AUTHORITY%%:*}"
if [[ -z "$UPSTREAM_HOST" ]]; then
    echo "[llm-proxy] 无法从 DOLL_LLM_UPSTREAM 推导 host：$UPSTREAM" >&2
    exit 2
fi
export DOLL_LLM_UPSTREAM="$UPSTREAM"
export DOLL_LLM_UPSTREAM_HOST="${DOLL_LLM_UPSTREAM_HOST:-$UPSTREAM_HOST}"
export DOLL_LLM_PROXY_LISTEN="${DOLL_LLM_PROXY_LISTEN:-127.0.0.1:8080}"
case "$DOLL_LLM_PROXY_LISTEN" in
    127.0.0.1:*|localhost:*) ;;
    *)
        echo "[llm-proxy] 只允许监听回环，收到：$DOLL_LLM_PROXY_LISTEN" >&2
        exit 2
        ;;
esac
export DOLL_LLM_CA_FILE="$CA_FILE"
export XDG_DATA_HOME="${XDG_DATA_HOME:-${TMPDIR:-/tmp}/doll-caddy/data}"
export XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${TMPDIR:-/tmp}/doll-caddy/config}"
mkdir -p "$XDG_DATA_HOME" "$XDG_CONFIG_HOME"

if [[ -z "${DOLL_LLM_API_KEY:-}" ]]; then
    echo "[llm-proxy] 缺少 DOLL_LLM_API_KEY（由反代注入 Authorization）" >&2
    exit 2
fi
if [[ ! -r "$CA_FILE" ]]; then
    echo "[llm-proxy] CA 文件不可读：$CA_FILE" >&2
    exit 2
fi
if [[ ! -r "$CONFIG" ]]; then
    echo "[llm-proxy] Caddyfile 不存在：$CONFIG" >&2
    exit 2
fi

if [[ -n "${DOLL_CADDY_BIN:-}" ]]; then
    CADDY="$DOLL_CADDY_BIN"
elif [[ -x "$CADDY_DEFAULT" ]]; then
    CADDY="$CADDY_DEFAULT"
elif command -v caddy >/dev/null 2>&1; then
    CADDY="$(command -v caddy)"
else
    echo "[llm-proxy] 找不到 caddy；先运行 tools/fetch_caddy.sh --arch aarch64" >&2
    exit 2
fi
if [[ ! -x "$CADDY" ]]; then
    echo "[llm-proxy] caddy 不可执行：$CADDY" >&2
    exit 2
fi

if ! "$CADDY" validate --config "$CONFIG" --adapter caddyfile >/dev/null; then
    echo "[llm-proxy] Caddyfile 校验失败：$CONFIG" >&2
    exit 2
fi

RESTART_SEC="${DOLL_LLM_PROXY_RESTART_SEC:-2}"
echo "[llm-proxy] listen=$DOLL_LLM_PROXY_LISTEN upstream=$DOLL_LLM_UPSTREAM host=$DOLL_LLM_UPSTREAM_HOST ca=$DOLL_LLM_CA_FILE caddy=$CADDY" >&2

child=""
stopping=0
stop_children() {
    stopping=1
    if [[ -n "$child" ]]; then
        kill -TERM "$child" 2>/dev/null || true
    fi
}
trap stop_children INT TERM

while :; do
    if [[ "$stopping" -eq 1 ]]; then
        exit 0
    fi
    "$CADDY" run --config "$CONFIG" --adapter caddyfile &
    child=$!
    rc=0
    wait "$child" || rc=$?
    child=""
    if [[ "$stopping" -eq 1 ]]; then
        exit 0
    fi
    echo "[llm-proxy] caddy 退出 rc=$rc，${RESTART_SEC}s 后重启" >&2
    sleep "$RESTART_SEC" || true
done
