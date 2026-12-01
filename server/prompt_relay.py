#!/usr/bin/env python3
"""Relay between ZeroClaw and llama-server on the Jetson Nano.

The Nano reads prompt tokens at ~13/s (~77 ms each), so the prompt is the
bottleneck. ZeroClaw's own system prompt plus tool schemas is ~4,600 tokens
(~6-8 minutes per uncached message). This relay keeps the agent usable:

1. A short, fixed system prompt replaces ZeroClaw's.
2. Tools: only an allow-list is passed on, with compact descriptions, no
   parameter prose, sorted by name. The system prompt + tool block is
   byte-identical on every request, so llama-server's prompt cache reuses it.
3. The processed prefix is saved to disk (llama-server --slot-save-path) and
   restored when the relay starts, so even a restart doesn't re-read it.
4. Tool results are truncated; tool loops are capped.
5. Tool calls coming back are validated in code (known tool, JSON arguments,
   required fields). Invalid -> one retry at temperature 0 -> escalation to
   Claude if ANTHROPIC_API_KEY is set, otherwise an honest "couldn't".
6. Qwen3 "thinking" is turned off; ZeroClaw's timestamp prefix is stripped.

Runs on Python 3.6+ (the Nano's system Python), standard library only.

  python3 prompt_relay.py --listen 127.0.0.1:8082 --upstream http://127.0.0.1:8080
"""
import argparse
import copy
import hashlib
import json
import os
import re
import socketserver
import sys
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))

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

SYSTEM_PROMPT_TOOLS = (
    "You are Jetson, a voice assistant that runs offline on a Jetson Nano at the user's "
    "home, using the Qwen3-1.7B model, reached through an M5Stack Fire. Answers are shown "
    "on a tiny screen: at most three short sentences, no preamble, don't repeat the question.\n"
    "Use a tool only when the request needs it:\n"
    "- memory_store: the user tells you something to remember.\n"
    "- memory_recall: the user asks about something they told you before.\n"
    "- web_search_tool: current events, or a place/company/site you need to look up.\n"
    "- web_fetch: read a page when you have its full URL.\n"
    "- glob_search / file_read: files in your own workspace on the Jetson.\n"
    "Otherwise answer directly. After a tool result, answer in plain words. "
    "You can't see the user's computer, phone or desktop. "
    "If you can't do something, say so in one sentence. Never invent facts."
)

# Tools the small model may use, with the short descriptions it sees.
ALLOWED_TOOLS = {
    "memory_store": "Save a fact the user wants remembered.",
    "memory_recall": "Search saved facts.",
    "web_fetch": "Fetch a web page by URL and return its text.",
    "glob_search": "List workspace files matching a glob pattern.",
    "file_read": "Read a text file from the workspace.",
    "web_search_tool": "Search the web; returns titles, URLs and snippets.",
}
MAX_HISTORY_TURNS = 3  # user turns kept from an ongoing conversation
MAX_TOOL_RESULT_CHARS = 1200
MAX_TOOL_ROUNDS = 3
MAX_REPLY_TOKENS = 200

TIMESTAMP_RE = re.compile(r"^\s*\[\d{4}-\d\d-\d\d[ T]\d\d:\d\d(:\d\d)?[^\]]*\]\s*")

UPSTREAM = "http://127.0.0.1:8080"
DUMP_DIR = "/tmp"
TOOLS_CACHE = os.path.join(HERE, "relay-tools.json")
state = {"tools": None, "prefix_ready": False, "save_as": None, "model": ""}


def log(*a):
    sys.stderr.write(time.strftime("%F %T relay: ") + " ".join(str(x) for x in a) + "\n")
    sys.stderr.flush()


def dump(name, obj):
    try:
        with open(os.path.join(DUMP_DIR, "relay-last-%s.json" % name), "w") as f:
            json.dump(obj, f, indent=1)
    except Exception:
        pass


# ------------------------------------------------------------------ tools

def compact_schema(schema):
    """Keep names, types, enums and required fields; drop descriptions/examples."""
    if not isinstance(schema, dict):
        return schema
    out = {}
    for k in ("type", "enum", "required", "items"):
        if k in schema:
            out[k] = compact_schema(schema[k]) if k == "items" else schema[k]
    if "properties" in schema:
        out["properties"] = {n: compact_schema(p) for n, p in sorted(schema["properties"].items())}
    if out.get("type") == "object" and "properties" not in out:
        out["properties"] = {}
    return out


def compact_tools(tools):
    kept = []
    for t in tools or []:
        fn = t.get("function", {})
        name = fn.get("name")
        if name in ALLOWED_TOOLS:
            kept.append({"type": "function", "function": {
                "name": name,
                "description": ALLOWED_TOOLS[name],
                "parameters": compact_schema(fn.get("parameters", {"type": "object"})),
            }})
    kept.sort(key=lambda t: t["function"]["name"])
    return kept


def remember_tools(tools):
    """Persist the compact tool block, so the prefix can be warmed at startup."""
    if tools and tools != state["tools"]:
        state["tools"] = tools
        # the cached prefix on disk no longer matches: save a new one after this request
        state["save_as"] = "prefix-%s.bin" % prefix_hash(tools, state["model"])
        try:
            with open(TOOLS_CACHE, "w") as f:
                json.dump(tools, f, sort_keys=True)
        except Exception as e:
            log("can't save tools:", e)


def prefix_messages(tools):
    return [{"role": "system", "content": SYSTEM_PROMPT_TOOLS if tools else SYSTEM_PROMPT}]


def prefix_hash(tools, model=""):
    blob = json.dumps({"s": prefix_messages(tools), "t": tools, "m": model}, sort_keys=True)
    return hashlib.sha1(blob.encode()).hexdigest()[:12]


# ------------------------------------------------------------------ request rewrite

def tool_rounds(msgs):
    """Number of tool rounds since the last user message."""
    n = 0
    for m in reversed(msgs):
        if m.get("role") == "user":
            break
        if m.get("role") == "assistant" and m.get("tool_calls"):
            n += 1
    return n


def rewrite(req):
    msgs = req.get("messages") or []
    kept = []
    for m in msgs:
        if m.get("role") == "system":
            continue
        m = dict(m)
        if m.get("role") == "user" and isinstance(m.get("content"), str):
            m["content"] = TIMESTAMP_RE.sub("", m["content"], count=1)
        if m.get("role") == "tool" and isinstance(m.get("content"), str) \
                and len(m["content"]) > MAX_TOOL_RESULT_CHARS:
            m["content"] = m["content"][:MAX_TOOL_RESULT_CHARS] + "\n[...truncated]"
        kept.append(m)

    # Keep only the last few user turns of a conversation (and everything after
    # them, so tool calls stay paired with their results): each extra token
    # costs ~77 ms to read on the Nano.
    user_idx = [i for i, m in enumerate(kept) if m.get("role") == "user"]
    if len(user_idx) > MAX_HISTORY_TURNS:
        kept = kept[user_idx[-MAX_HISTORY_TURNS]:]

    tools = compact_tools(req.get("tools"))
    if tools:
        remember_tools(tools)
    if tools and tool_rounds(kept) >= MAX_TOOL_ROUNDS:
        log("tool round limit reached: asking for a plain answer")
        tools = []

    req["messages"] = prefix_messages(tools) + kept
    req.pop("tool_choice", None)
    if tools:
        req["tools"] = tools
    else:
        req.pop("tools", None)
    kwargs = req.get("chat_template_kwargs") or {}
    kwargs["enable_thinking"] = False
    req["chat_template_kwargs"] = kwargs
    req["max_tokens"] = min(int(req.get("max_tokens") or MAX_REPLY_TOKENS), MAX_REPLY_TOKENS)
    req["cache_prompt"] = True
    return req, tools


# ------------------------------------------------------------------ validation

def check_tool_calls(resp, tools):
    """Return None if the reply is usable, else a reason string."""
    try:
        msg = resp["choices"][0]["message"]
    except (KeyError, IndexError, TypeError):
        return "no message"
    calls = msg.get("tool_calls") or []
    if not calls:
        text = (msg.get("content") or "").strip()
        if "<tool_call>" in text or text.startswith("{\"name\""):
            return "tool call written as text"
        return None if text else "empty reply"
    specs = {t["function"]["name"]: t["function"].get("parameters", {}) for t in tools}
    for c in calls:
        fn = c.get("function", {})
        name = fn.get("name")
        if name not in specs:
            return "unknown tool %r" % name
        try:
            args = json.loads(fn.get("arguments") or "{}")
        except ValueError:
            return "arguments for %s are not JSON" % name
        if not isinstance(args, dict):
            return "arguments for %s are not an object" % name
        props = specs[name].get("properties", {})
        for r in specs[name].get("required", []):
            if args.get(r) in (None, ""):
                return "%s is missing %r" % (name, r)
        for k, v in args.items():
            want = props.get(k, {}).get("type")
            if want == "string" and not isinstance(v, str):
                return "%s.%s should be text" % (name, k)
            if want in ("integer", "number") and not isinstance(v, (int, float)):
                return "%s.%s should be a number" % (name, k)
    return None


def chat_response(text, model="relay"):
    return {"id": "relay-%d" % int(time.time() * 1000), "object": "chat.completion",
            "created": int(time.time()), "model": model,
            "choices": [{"index": 0, "finish_reason": "stop",
                         "message": {"role": "assistant", "content": text}}],
            "usage": {"prompt_tokens": 0, "completion_tokens": 0, "total_tokens": 0}}


# ------------------------------------------------------------------ Claude escalation (optional)
# Python 3.6 can't run the Anthropic SDK (it needs 3.8+), so this is raw HTTP.

def claude_key():
    return os.environ.get("ANTHROPIC_API_KEY", "").strip()


def ask_claude(messages):
    """Answer with Claude when the small model can't. Returns text or None."""
    key = claude_key()
    if not key:
        return None
    convo = []
    for m in messages:
        if m.get("role") == "user" and isinstance(m.get("content"), str):
            convo.append({"role": "user", "content": m["content"]})
        elif m.get("role") == "assistant" and m.get("content") and not m.get("tool_calls"):
            convo.append({"role": "assistant", "content": m["content"]})
    while convo and convo[0]["role"] != "user":
        convo.pop(0)
    if not convo:
        return None
    body = {
        "model": os.environ.get("CLAUDE_MODEL", "claude-opus-5-5"),
        "max_tokens": 1024,
        "system": "You answer questions from a pocket voice assistant. The answer is shown "
                  "on a tiny screen: at most three short sentences, plain text, no markdown.",
        "messages": convo,
        "output_config": {"effort": "low"},
        "fallbacks": "default",
    }
    req = urllib.request.Request(
        "https://api.anthropic.com/v1/messages", json.dumps(body).encode(),
        {"content-type": "application/json", "x-api-key": key,
         "anthropic-version": "2023-06-01",
         "anthropic-beta": "server-side-fallback-2026-07-01"})
    try:
        r = json.load(urllib.request.urlopen(req, timeout=60))
    except urllib.error.HTTPError as e:
        log("claude HTTP %d: %s" % (e.code, e.read()[:200]))
        return None
    except Exception as e:
        log("claude failed:", e)
        return None
    if r.get("stop_reason") == "refusal":
        return "I can't help with that one."
    text = " ".join(b.get("text", "") for b in r.get("content", []) if b.get("type") == "text").strip()
    return text or None


# ------------------------------------------------------------------ upstream

def upstream(path, body=None, method=None, timeout=1800):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(UPSTREAM + path, data, {"Content-Type": "application/json"},
                                 method=method or ("POST" if data else "GET"))
    return json.load(urllib.request.urlopen(req, timeout=timeout))


def complete(req, tools):
    """Chat completion with validation, one retry and escalation."""
    t = time.time()
    resp = upstream("/v1/chat/completions", req)
    reason = check_tool_calls(resp, tools)
    if reason:
        log("invalid reply (%s), retrying at temperature 0" % reason)
        retry = copy.deepcopy(req)
        retry["temperature"] = 0.0
        retry["seed"] = int(time.time())
        resp = upstream("/v1/chat/completions", retry)
        reason = check_tool_calls(resp, tools)
    if reason:
        log("still invalid (%s), escalating" % reason)
        text = ask_claude(req["messages"])
        resp = chat_response(text or "Sorry, I couldn't do that reliably. Try asking more simply.")
    timings = resp.get("timings") or {}
    log("%.1fs prompt=%s (cached %s) gen=%s tools=%d%s" % (
        time.time() - t, timings.get("prompt_n"), timings.get("cache_n"),
        timings.get("predicted_n"), len(tools),
        " -> tool_call " + ",".join(c["function"]["name"] for c in
                                    (resp["choices"][0]["message"].get("tool_calls") or []))
        if resp.get("choices") and resp["choices"][0]["message"].get("tool_calls") else ""))
    return resp


ESCALATE_RE = re.compile(r"^\s*(ask|hey)\s+claude\b[,:]?\s*", re.I)


def handle_chat(raw):
    dump("in", raw)
    req, tools = rewrite(copy.deepcopy(raw))
    # Spoken "ask Claude ..." goes straight to Claude when a key is configured.
    last_user = next((m for m in reversed(req["messages"]) if m.get("role") == "user"), None)
    if last_user and isinstance(last_user.get("content"), str) and ESCALATE_RE.match(last_user["content"]):
        q = ESCALATE_RE.sub("", last_user["content"])
        text = ask_claude([{"role": "user", "content": q}]) if claude_key() else \
            "Claude isn't set up on the Jetson yet (no API key)."
        resp = chat_response(text or "Claude didn't answer.")
    else:
        dump("out", req)
        resp = complete(req, tools)
    dump("resp", resp)
    if state["save_as"]:
        try:
            upstream("/slots/0?action=save", {"filename": state["save_as"]}, timeout=300)
            log("saved new prefix", state["save_as"])
        except Exception as e:
            log("prefix save failed:", e)
        state["save_as"] = None
    return resp


# ------------------------------------------------------------------ prefix cache on disk

def warm_prefix():
    """Restore (or build and save) the processed system+tools prefix in slot 0."""
    try:
        with open(TOOLS_CACHE) as f:
            tools = json.load(f)
    except (OSError, ValueError):
        tools = []
    state["tools"] = tools or None
    for _ in range(120):  # wait for llama-server
        try:
            upstream("/health", timeout=5)
            break
        except Exception:
            time.sleep(2)
    try:  # the saved KV cache is only valid for the same model file
        model = os.path.basename(upstream("/props", timeout=10).get("model_path", ""))
    except Exception:
        model = ""
    state["model"] = model
    name = "prefix-%s.bin" % prefix_hash(tools, model)
    t = time.time()
    try:
        r = upstream("/slots/0?action=restore", {"filename": name}, timeout=300)
        log("restored prefix %s (%s tokens) in %.1fs" % (name, r.get("n_restored"), time.time() - t))
        state["prefix_ready"] = True
        return
    except Exception as e:
        log("no saved prefix %s (%s); building it" % (name, getattr(e, "code", e)))
    try:
        req = {"messages": prefix_messages(tools) + [{"role": "user", "content": "hi"}],
               "max_tokens": 1, "cache_prompt": True,
               "chat_template_kwargs": {"enable_thinking": False}}
        if tools:
            req["tools"] = tools
        upstream("/v1/chat/completions", req)
        upstream("/slots/0?action=save", {"filename": name}, timeout=300)
        log("built and saved prefix %s in %.1fs" % (name, time.time() - t))
        state["prefix_ready"] = True
    except Exception as e:
        log("prefix warm-up failed:", e)


# ------------------------------------------------------------------ HTTP plumbing

class ThreadingServer(socketserver.ThreadingMixIn, HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


chat_lock = threading.Lock()  # one slot upstream: serialise chat requests


class Handler(BaseHTTPRequestHandler):
    def _send(self, status, data, ctype="application/json", headers=()):
        self.send_response(status)
        for k, v in headers:
            if k.lower() not in ("content-length", "transfer-encoding", "connection", "content-type"):
                self.send_header(k, v)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _forward(self, body=None):
        headers = {k: v for k, v in self.headers.items()
                   if k.lower() not in ("host", "content-length", "connection")}
        req = urllib.request.Request(UPSTREAM + self.path, data=body, headers=headers, method=self.command)
        try:
            resp = urllib.request.urlopen(req, timeout=1800)
            status, rheaders, data = resp.status, resp.getheaders(), resp.read()
        except urllib.error.HTTPError as e:
            status, rheaders, data = e.code, list(e.headers.items()), e.read()
        except Exception as e:
            status, rheaders = 502, []
            data = json.dumps({"error": {"message": "relay: " + str(e)}}).encode()
        ctype = dict((k.lower(), v) for k, v in rheaders).get("content-type", "application/json")
        self._send(status, data, ctype, rheaders)

    def do_GET(self):
        self._forward()

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if not self.path.rstrip("/").endswith("/chat/completions"):
            return self._forward(body)
        try:
            raw = json.loads(body.decode("utf-8"))
        except ValueError:
            return self._forward(body)
        if raw.get("stream"):
            raw["stream"] = False  # validation needs the whole reply; ZeroClaw doesn't stream here
        try:
            with chat_lock:
                resp = handle_chat(raw)
            self._send(200, json.dumps(resp).encode())
        except urllib.error.HTTPError as e:
            self._send(e.code, e.read())
        except Exception as e:
            log("chat failed:", e)
            self._send(502, json.dumps({"error": {"message": "relay: " + str(e)}}).encode())

    def log_message(self, fmt, *args):
        pass


def main():
    global UPSTREAM
    ap = argparse.ArgumentParser()
    ap.add_argument("--listen", default="127.0.0.1:8082")
    ap.add_argument("--upstream", default="http://127.0.0.1:8080")
    ap.add_argument("--no-warm", action="store_true", help="skip restoring the cached prefix")
    a = ap.parse_args()
    host, port = a.listen.rsplit(":", 1)
    UPSTREAM = a.upstream.rstrip("/")
    if not a.no_warm:
        threading.Thread(target=warm_prefix, daemon=True).start()
    log("listening on", a.listen, "-> upstream", UPSTREAM,
        "| claude escalation", "ON" if claude_key() else "off (no ANTHROPIC_API_KEY)")
    ThreadingServer((host, int(port)), Handler).serve_forever()


if __name__ == "__main__":
    main()
