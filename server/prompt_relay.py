#!/usr/bin/env python3
"""Tiny relay between ZeroClaw and llama-server on the Jetson Nano.

ZeroClaw always sends a ~8,500-character system prompt (mostly a built-in
docs skill that can't be switched off). The Nano reads input at ~10 tokens/s,
so that prompt alone costs minutes per conversation. This relay replaces the
system prompt with a short one, drops tool definitions, and forwards
everything else unchanged.

Runs on Python 3.6+ (the Nano's system Python), standard library only.

  python3 prompt_relay.py --listen 127.0.0.1:8082 --upstream http://127.0.0.1:8080
"""
import argparse
import json
import re
import socketserver
import sys
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, HTTPServer

SYSTEM_PROMPT = (
    "You are Jetson, a small offline assistant on a Jetson Nano. Your answers are "
    "shown on a tiny screen, so answer directly in at most three short sentences, "
    "with no preamble and without repeating the question.\n"
    "You CAN: answer questions, explain, do maths, translate, rewrite or summarise "
    "text, and give ideas or advice.\n"
    "You CANNOT: see files, run commands, browse the web, check the news or weather, "
    "or remember earlier conversations. If asked for one of those, say in one "
    "sentence that you can't. If you don't know something, say so."
)


TIMESTAMP_RE = re.compile(r"^\s*\[\d{4}-\d\d-\d\d[ T]\d\d:\d\d(:\d\d)?[^\]]*\]\s*")


class ThreadingServer(socketserver.ThreadingMixIn, HTTPServer):
    daemon_threads = True


def rewrite(body):
    try:
        req = json.loads(body.decode("utf-8"))
    except ValueError:
        return body
    msgs = req.get("messages")
    if isinstance(msgs, list):
        kept = [m for m in msgs if m.get("role") != "system"]
        # ZeroClaw prefixes user messages with "[YYYY-MM-DD HH:MM:SS +00:00] ";
        # small models answer worse with it (they treat it as context to
        # respond to), so strip it.
        for m in kept:
            if m.get("role") == "user" and isinstance(m.get("content"), str):
                m["content"] = TIMESTAMP_RE.sub("", m["content"], count=1)
        req["messages"] = [{"role": "system", "content": SYSTEM_PROMPT}] + kept
    req.pop("tools", None)
    req.pop("tool_choice", None)
    # Qwen3 thinks before answering by default; on the Nano that's 100+
    # wasted tokens per reply. Turn it off and cap reply length.
    kwargs = req.get("chat_template_kwargs") or {}
    kwargs["enable_thinking"] = False
    req["chat_template_kwargs"] = kwargs
    req["max_tokens"] = min(int(req.get("max_tokens") or 120), 120)
    return json.dumps(req).encode("utf-8")


class Handler(BaseHTTPRequestHandler):
    upstream = "http://127.0.0.1:8080"

    def _forward(self, body=None):
        url = self.upstream + self.path
        headers = {k: v for k, v in self.headers.items()
                   if k.lower() not in ("host", "content-length", "connection")}
        req = urllib.request.Request(url, data=body, headers=headers, method=self.command)
        try:
            resp = urllib.request.urlopen(req, timeout=1800)
            status, rheaders, data = resp.status, resp.getheaders(), resp.read()
        except urllib.error.HTTPError as e:
            status, rheaders, data = e.code, e.headers.items(), e.read()
        except Exception as e:  # upstream down
            status, rheaders = 502, [("Content-Type", "application/json")]
            data = json.dumps({"error": {"message": "relay: " + str(e)}}).encode()
        self.send_response(status)
        for k, v in rheaders:
            if k.lower() not in ("content-length", "transfer-encoding", "connection"):
                self.send_header(k, v)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        self._forward()

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.path.rstrip("/").endswith("/chat/completions"):
            body = rewrite(body)
        self._forward(body)

    def log_message(self, fmt, *args):
        sys.stderr.write("relay: " + (fmt % args) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--listen", default="127.0.0.1:8082")
    ap.add_argument("--upstream", default="http://127.0.0.1:8080")
    a = ap.parse_args()
    host, port = a.listen.rsplit(":", 1)
    Handler.upstream = a.upstream.rstrip("/")
    ThreadingServer((host, int(port)), Handler).serve_forever()


if __name__ == "__main__":
    main()
