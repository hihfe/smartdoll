#!/usr/bin/env bash
# e2e_llm_proxy_caddy：本地自签 TLS 上游 + Caddy 反代，验证 key 注入、Host/SNI、
# SSE 首增量与 [DONE]。没有 caddy / openssl / python3 时以 77 退出（CTest SKIP）。
set -euo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
OUT_DIR="${2:-$ROOT/build/e2e-llm-proxy-caddy}"
LLM_PID=""
PROXY_PID=""

cleanup() {
    if [[ -n "$PROXY_PID" ]]; then
        kill -TERM "$PROXY_PID" 2>/dev/null || true
        wait "$PROXY_PID" 2>/dev/null || true
    fi
    if [[ -n "$LLM_PID" ]]; then
        kill -TERM "$LLM_PID" 2>/dev/null || true
        wait "$LLM_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

dump_logs() {
    echo "--- proxy.log ---" >&2
    cat "$OUT_DIR/proxy.log" >&2 2>/dev/null || true
    echo "--- llm.log ---" >&2
    cat "$OUT_DIR/llm.log" >&2 2>/dev/null || true
}

skip() {
    echo "e2e_llm_proxy_caddy: $*, skip" >&2
    exit 77
}

find_caddy() {
    if [[ -n "${DOLL_CADDY_BIN:-}" && -x "${DOLL_CADDY_BIN}" ]]; then
        echo "$DOLL_CADDY_BIN"
        return 0
    fi
    case "$(uname -m)" in
        x86_64|amd64) arch=amd64 ;;
        aarch64|arm64) arch=arm64 ;;
        *) return 1 ;;
    esac
    for candidate in "$ROOT/vendor/caddy/$arch/caddy" "$ROOT/vendor/caddy/caddy"; do
        if [[ -x "$candidate" ]]; then
            echo "$candidate"
            return 0
        fi
    done
    command -v caddy 2>/dev/null || return 1
}

CADDY="$(find_caddy || true)"
[[ -n "$CADDY" ]] || skip "caddy not found (run tools/fetch_caddy.sh)"
command -v openssl >/dev/null 2>&1 || skip "openssl not found"
command -v python3 >/dev/null 2>&1 || skip "python3 not found"

# Caddy 2.11 对 text/event-stream 可能自动 flush；这条仍是部署不变量，
# 用静态检查锁住，避免以后误删后只在板端才暴露。
grep -q 'flush_interval -1' "$ROOT/tools/caddy/Caddyfile" || {
    echo "e2e_llm_proxy_caddy: Caddyfile 缺少 flush_interval -1" >&2
    exit 1
}
grep -Eq '^[[:space:]]*bind[[:space:]]+127\.0\.0\.1[[:space:]]*$' "$ROOT/tools/caddy/Caddyfile" || {
    echo "e2e_llm_proxy_caddy: Caddyfile 缺少 bind 127.0.0.1" >&2
    exit 1
}

# 反代只允许回环；非回环监听必须在启动前被拒绝。
set +e
DOLL_CADDY_BIN="$CADDY" DOLL_LLM_API_KEY=probe \
DOLL_LLM_CA_FILE="$ROOT/data/ca/cacert.pem" \
DOLL_LLM_PROXY_LISTEN=:8080 \
"$ROOT/tools/caddy/run_llm_proxy.sh" >/dev/null 2>&1
NON_LOOP_RC=$?
set -e
if [[ "$NON_LOOP_RC" -ne 2 ]]; then
    echo "e2e_llm_proxy_caddy: non-loopback listen was not rejected (rc=$NON_LOOP_RC)" >&2
    exit 1
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"

read -r LLM_PORT PROXY_PORT < <(python3 - <<'PY'
import socket

socks = []
try:
    for _ in range(2):
        sock = socket.socket()
        sock.bind(("127.0.0.1", 0))
        socks.append(sock)
    print(*(sock.getsockname()[1] for sock in socks))
finally:
    for sock in socks:
        sock.close()
PY
)

# 自签 CA + localhost 服务端证书；只用于本机 e2e，不进入部署包。
openssl req -x509 -newkey rsa:2048 -nodes \
    -keyout "$OUT_DIR/ca.key" -out "$OUT_DIR/ca.pem" \
    -days 1 -subj "/CN=doll-e2e-ca" >/dev/null 2>&1
openssl req -newkey rsa:2048 -nodes \
    -keyout "$OUT_DIR/server.key" -out "$OUT_DIR/server.csr" \
    -subj "/CN=localhost" >/dev/null 2>&1
cat >"$OUT_DIR/server.ext" <<'EOF'
subjectAltName=DNS:localhost,IP:127.0.0.1
extendedKeyUsage=serverAuth
EOF
openssl x509 -req -in "$OUT_DIR/server.csr" \
    -CA "$OUT_DIR/ca.pem" -CAkey "$OUT_DIR/ca.key" -CAcreateserial \
    -out "$OUT_DIR/server.pem" -days 1 -extfile "$OUT_DIR/server.ext" \
    >/dev/null 2>&1

REPLY="反代真流式验证，第一块必须先到。"
python3 "$ROOT/tests/e2e/fake_llm_tls_server.py" \
    --port-file "$OUT_DIR/llm.port" \
    --report "$OUT_DIR/llm-report.json" \
    --reply "$REPLY" \
    --cert "$OUT_DIR/server.pem" \
    --key-file "$OUT_DIR/server.key" \
    --delay-ms 250 \
    >"$OUT_DIR/llm.log" 2>&1 &
LLM_PID=$!

for _ in $(seq 1 100); do
    [[ -s "$OUT_DIR/llm.port" ]] && break
    if ! kill -0 "$LLM_PID" 2>/dev/null; then
        dump_logs
        echo "e2e_llm_proxy_caddy: TLS upstream exited early" >&2
        exit 1
    fi
    sleep 0.05
done
[[ -s "$OUT_DIR/llm.port" ]] || {
    dump_logs
    echo "e2e_llm_proxy_caddy: TLS upstream did not publish a port" >&2
    exit 1
}
LLM_PORT="$(cat "$OUT_DIR/llm.port")"

DOLL_CADDY_BIN="$CADDY" \
DOLL_LLM_PROXY_CONFIG="$ROOT/tools/caddy/Caddyfile" \
DOLL_LLM_CA_FILE="$OUT_DIR/ca.pem" \
DOLL_LLM_API_KEY="proxy-test-key" \
DOLL_LLM_UPSTREAM="https://127.0.0.1:${LLM_PORT}" \
DOLL_LLM_UPSTREAM_HOST="localhost" \
DOLL_LLM_PROXY_LISTEN="127.0.0.1:${PROXY_PORT}" \
DOLL_LLM_PROXY_RESTART_SEC=0 \
"$ROOT/tools/caddy/run_llm_proxy.sh" >"$OUT_DIR/proxy.log" 2>&1 &
PROXY_PID=$!

READY=0
for _ in $(seq 1 100); do
    if ! kill -0 "$PROXY_PID" 2>/dev/null; then
        dump_logs
        echo "e2e_llm_proxy_caddy: caddy wrapper exited early" >&2
        exit 1
    fi
    if python3 - "$PROXY_PORT" <<'PY'
import http.client
import sys

try:
    conn = http.client.HTTPConnection("127.0.0.1", int(sys.argv[1]), timeout=0.5)
    conn.request("GET", "/healthz")
    resp = conn.getresponse()
    ok = resp.status == 200 and resp.read() == b"ok"
    conn.close()
    sys.exit(0 if ok else 1)
except Exception:
    sys.exit(1)
PY
    then
        READY=1
        break
    fi
    sleep 0.05
done
if [[ "$READY" -ne 1 ]]; then
    dump_logs
    echo "e2e_llm_proxy_caddy: proxy did not become healthy" >&2
    exit 1
fi

python3 - "$PROXY_PORT" <<'PY'
import http.client
import json
import sys
import time

port = int(sys.argv[1])
body = json.dumps({
    "model": "proxy-test-model",
    "stream": True,
    "messages": [{"role": "user", "content": "你好"}],
})
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
started = time.monotonic()
conn.request(
    "POST",
    "/v1/chat/completions",
    body=body,
    headers={
        "Content-Type": "application/json",
        "Authorization": "Bearer client-key-must-be-overwritten",
    },
)
resp = conn.getresponse()
first = resp.readline()
ttfb = time.monotonic() - started
rest = resp.read()
payload = first + rest
conn.close()

assert resp.status == 200, resp.status
assert first.startswith(b"data: "), first
assert b"[DONE]" in payload, payload
assert ttfb < 0.8, f"SSE first byte took {ttfb:.3f}s; proxy likely buffered"
print(f"proxy sse ok: ttfb={ttfb:.3f}s bytes={len(payload)}")
PY

python3 - "$OUT_DIR/llm-report.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as source:
    report = json.load(source)
assert report["requests"], "TLS upstream received no request"
request = report["requests"][-1]
assert request["authorization"] == "Bearer proxy-test-key", request["authorization"]
assert request["host"] == "localhost", request["host"]
assert request["accept_encoding"] == "identity", request["accept_encoding"]
assert request["path"] == "/v1/chat/completions", request["path"]
assert request["model"] == "proxy-test-model", request["model"]
print("proxy headers ok: authorization/host/encoding/path/model all match")
PY

echo "e2e_llm_proxy_caddy: PASS"
