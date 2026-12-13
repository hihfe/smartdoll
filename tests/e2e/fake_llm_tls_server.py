#!/usr/bin/env python3
"""本地 TLS OpenAI 兼容 SSE 上游，供 Caddy 反代 e2e 使用。

与 fake_llm_server.py 的区别：走 HTTPS，且按 --delay-ms 逐块 flush，便于验证
反代没有把 SSE 攒到最后。请求的 Authorization / path / model 写入 report。
"""
import argparse
import json
import os
import ssl
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def split_reply(reply, width=4):
    chars = list(reply)
    for at in range(0, len(chars), width):
        yield "".join(chars[at:at + width])


def write_report(path, report):
    temp = path + ".tmp"
    with open(temp, "w", encoding="utf-8") as out:
        json.dump(report, out, ensure_ascii=False, indent=2)
    os.replace(temp, path)


class Config:
    def __init__(self, args):
        self.reply = args.reply
        self.delay_s = args.delay_ms / 1000.0
        self.report_path = args.report
        self.lock = threading.Lock()
        self.requests = []

    def note(self, record):
        with self.lock:
            self.requests.append(record)
            write_report(self.report_path, {"requests": self.requests})


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    config = None

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        body = {}
        try:
            body = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            self.send_error(400, "body is not JSON")
            return

        self.config.note({
            "path": self.path,
            "authorization": self.headers.get("Authorization", ""),
            "host": self.headers.get("Host", ""),
            "accept_encoding": self.headers.get("Accept-Encoding", ""),
            "model": body.get("model", ""),
        })
        self.stream_sse()

    def stream_sse(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True

        for part in split_reply(self.config.reply):
            delta = {"choices": [{"delta": {"content": part}}]}
            line = "data: " + json.dumps(delta, ensure_ascii=False) + "\n\n"
            self.wfile.write(line.encode("utf-8"))
            self.wfile.flush()
            if self.config.delay_s:
                time.sleep(self.config.delay_s)

        finish = {"choices": [{"delta": {}, "finish_reason": "stop"}]}
        self.wfile.write(("data: " + json.dumps(finish) + "\n\n").encode("utf-8"))
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

    def log_message(self, fmt, *args):
        return


def main():
    parser = argparse.ArgumentParser(description="doll TLS fake LLM upstream")
    parser.add_argument("--port-file", required=True)
    parser.add_argument("--report", required=True)
    parser.add_argument("--reply", required=True)
    parser.add_argument("--cert", required=True)
    parser.add_argument("--key-file", required=True)
    parser.add_argument("--delay-ms", type=int, default=0)
    args = parser.parse_args()

    Handler.config = Config(args)
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    httpd.daemon_threads = True
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(args.cert, args.key_file)
    httpd.socket = context.wrap_socket(httpd.socket, server_side=True)

    with open(args.port_file, "w", encoding="utf-8") as out:
        out.write(str(httpd.server_address[1]))
    sys.stderr.write("fake TLS llm server on 127.0.0.1:%d\n" % httpd.server_address[1])
    sys.stderr.flush()
    httpd.serve_forever()


if __name__ == "__main__":
    main()
