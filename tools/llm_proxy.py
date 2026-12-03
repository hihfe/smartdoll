#!/usr/bin/env python3
"""最小 LLM 本地反代：明文 HTTP 入、HTTPS 出。

玩法偶侧（03/06）只对 http://127.0.0.1:8080 说明文 HTTP，TLS 在本地终结，
与 doc/llm-proxy.caddy 的边界一致。没有 Caddy 时用它做开发联调；它只转发
请求与 SSE 响应，不解析报文，也不保存 API key（Authorization 由 06 填、
本代理原样透传）。

用法：
    python3 tools/llm_proxy.py
    python3 tools/llm_proxy.py --port 8080 --upstream https://api.deepseek.com

环境变量：DOLL_LLM_PROXY_PORT / DOLL_LLM_UPSTREAM（命令行优先）。
"""
import argparse
import http.client
import http.server
import os
import ssl
import sys
import urllib.parse

HOP_HEADERS = {"host", "connection", "transfer-encoding",
               "content-length", "accept-encoding"}


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    upstream = urllib.parse.urlsplit("https://api.deepseek.com")
    timeout = 180

    def do_POST(self):
        self._forward("POST")

    def do_GET(self):
        self._forward("GET")

    def _forward(self, method):
        conn = None
        try:
            length = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(length) if length else None

            headers = {k: v for k, v in self.headers.items()
                       if k.lower() not in HOP_HEADERS}
            headers["Host"] = self.upstream.netloc
            headers["Accept-Encoding"] = "identity"
            if body is not None:
                headers["Content-Length"] = str(len(body))

            path = self.upstream.path.rstrip("/") + self.path
            conn = http.client.HTTPSConnection(
                self.upstream.hostname, self.upstream.port or 443,
                timeout=self.timeout, context=ssl.create_default_context())
            conn.request(method, path, body=body, headers=headers)
            resp = conn.getresponse()

            # 用 EOF 结束（Connection: close）：03 支持无 Content-Length 的体，
            # 且不需要在本代理里重新做 chunked 编码。
            self.send_response_only(resp.status)
            for key, value in resp.getheaders():
                if key.lower() not in ("connection", "transfer-encoding",
                                       "content-length", "content-encoding"):
                    self.send_header(key, value)
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True

            while True:
                line = resp.readline()
                if not line:
                    break
                self.wfile.write(line)
                self.wfile.flush()

            sys.stderr.write("proxy %s %s -> %d\n" % (method, self.path, resp.status))
            sys.stderr.flush()
        except Exception as exc:  # 上游抖动不退出代理；尽量回 502
            sys.stderr.write("proxy error: %r\n" % (exc,))
            sys.stderr.flush()
            if conn is not None:
                conn.close()
            try:
                self.send_error(502, "upstream error")
            except Exception:
                pass

    def log_message(self, fmt, *args):
        return


def main():
    parser = argparse.ArgumentParser(description="doll LLM 本地反代")
    parser.add_argument("--listen", default="127.0.0.1")
    parser.add_argument("--port", type=int,
                        default=int(os.environ.get("DOLL_LLM_PROXY_PORT", "8080")))
    parser.add_argument("--upstream",
                        default=os.environ.get("DOLL_LLM_UPSTREAM",
                                               "https://api.deepseek.com"))
    parser.add_argument("--timeout", type=int, default=180)
    args = parser.parse_args()

    Handler.upstream = urllib.parse.urlsplit(args.upstream)
    Handler.timeout = args.timeout
    if Handler.upstream.scheme != "https" or not Handler.upstream.hostname:
        parser.error("--upstream must be an https:// URL")

    http.server.ThreadingHTTPServer.allow_reuse_address = True
    server = http.server.ThreadingHTTPServer((args.listen, args.port), Handler)
    server.daemon_threads = True
    sys.stderr.write("llm proxy %s:%d -> %s\n"
                     % (args.listen, args.port, Handler.upstream.geturl()))
    sys.stderr.flush()
    server.serve_forever()


if __name__ == "__main__":
    main()
