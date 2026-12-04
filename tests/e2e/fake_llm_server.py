#!/usr/bin/env python3
"""确定性 OpenAI 兼容 SSE 上游，供 dialog_llm_wire.sh 校验真实 HTTP 线格式。

服务绑定 127.0.0.1:0，把实际端口写进 --port-file；收到请求后校验
Authorization / model / 最后一条 user 消息，再把 --reply 切成多块 SSE 返回。
校验结果写进 --report，脚本据此断言“06→02→03 真的走通了 HTTP/SSE”。
"""
import argparse
import json
import os
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def last_user_content(messages):
    if not isinstance(messages, list):
        return ""
    for message in reversed(messages):
        if isinstance(message, dict) and message.get("role") == "user":
            return message.get("content", "")
    return ""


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
        self.key = args.key
        self.model = args.model
        self.user = args.user
        self.reply = args.reply
        self.report_path = args.report
        self.lock = threading.Lock()
        self.received = False
        self.ok = True
        self.error = ""
        self.requests = []

    def validate(self, record, body):
        if self.key and record["authorization"] != "Bearer " + self.key:
            return "unexpected Authorization header"
        if self.model and record["model"] != self.model:
            return "unexpected model"
        if self.user and record["user"] != self.user:
            return "unexpected user message"
        if body.get("stream") is not True:
            return "stream must be true"
        return ""

    def note(self, record, error):
        with self.lock:
            self.received = True
            self.requests.append(record)
            if error and not self.error:
                self.error = error
            self.ok = self.ok and error == ""
            report = {
                "ok": self.received and self.ok and self.error == "",
                "error": self.error,
                "requests": self.requests,
            }
            write_report(self.report_path, report)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    config = None

    def do_POST(self):
        body = self.read_json_body()
        if body is None:
            return
        record = self.describe_request(body)
        error = self.config.validate(record, body)
        self.config.note(record, error)
        if error:
            self.send_error(400, error)
            return
        self.send_sse_reply()

    def read_json_body(self):
        raw = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        try:
            return json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            self.send_error(400, "body is not JSON")
            return None

    def describe_request(self, body):
        return {
            "path": self.path,
            "authorization": self.headers.get("Authorization", ""),
            "model": body.get("model", ""),
            "user": last_user_content(body.get("messages")),
        }

    def send_sse_reply(self):
        lines = []
        for part in split_reply(self.config.reply):
            delta = {"choices": [{"delta": {"content": part}}]}
            lines.append("data: " + json.dumps(delta, ensure_ascii=False) + "\n\n")
        finish = {"choices": [{"delta": {}, "finish_reason": "stop"}]}
        lines.append("data: " + json.dumps(finish) + "\n\n")
        lines.append("data: [DONE]\n\n")
        payload = "".join(lines).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)
        self.wfile.flush()

    def log_message(self, fmt, *args):
        return


def main():
    parser = argparse.ArgumentParser(description="doll e2e fake LLM upstream")
    parser.add_argument("--port-file", required=True)
    parser.add_argument("--report", required=True)
    parser.add_argument("--key", default="")
    parser.add_argument("--model", default="")
    parser.add_argument("--user", default="")
    parser.add_argument("--reply", required=True)
    args = parser.parse_args()

    Handler.config = Config(args)
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    with open(args.port_file, "w", encoding="utf-8") as out:
        out.write(str(server.server_address[1]))
    sys.stderr.write("fake llm server on 127.0.0.1:%d\n" % server.server_address[1])
    sys.stderr.flush()
    server.serve_forever()


if __name__ == "__main__":
    main()
