#!/usr/bin/env python3
"""fire-companion voice server for the Jetson Nano.

Receives recordings from the M5Stack Fire, transcribes them with whisper.cpp,
files notes/tasks/reminders with the local LLM (llama-server), answers spoken
questions through ZeroClaw, and keeps reminders/alerts for the Fire to fetch.

Standard library only, Python 3.6+ (the Nano's system Python).

HTTP API (all /api/* calls need header  X-Token: <token>):
  POST /api/notes?kind=note|ask&id=<uuid>&recorded=<epoch>
       body: 16 kHz mono audio, Content-Type audio/wav or audio/x-ima-adpcm
       note -> 202 {"id", "status": "queued"}     (processed in background)
       ask  -> 200 {"id", "question", "answer"}   (answered before replying)
  GET  /api/sync       -> {"now", "reminders": [...], "messages": [...], "tasks": [...]}
  POST /api/ack        body {"messages": [ids], "reminders": [ids]}
  POST /api/notify     body: plain text  -> queues an alert for the Fire
  GET  /?t=<token>     -> web page with notes and tasks (sets a cookie)
"""
import argparse
import audioop
import datetime as dt
import html
import json
import os
import queue
import re
import secrets
import socketserver
import sqlite3
import subprocess
import sys
import threading
import time
import traceback
import urllib.parse
import urllib.request
import uuid
import wave
from http.server import BaseHTTPRequestHandler, HTTPServer

HOME = os.path.expanduser("~")
CFG = {
    "listen": "0.0.0.0:8765",
    "data_dir": os.path.join(HOME, "fire-notes"),
    "token_file": os.path.join(HOME, "fire-companion", "token"),
    "whisper_bin": os.path.join(HOME, ".local", "bin", "whisper-cli"),
    "whisper_model": os.path.join(HOME, "models", "ggml-base.en.bin"),
    "llm_url": "http://127.0.0.1:8080/v1/chat/completions",
    "zeroclaw_bin": os.path.join(HOME, "zeroclaw", "zeroclaw"),
    "zeroclaw_agent": "jetson",
    "max_audio_bytes": 8 * 1024 * 1024,
}
SAMPLE_RATE = 16000

db_lock = threading.Lock()
jobs = queue.Queue()


def log(*a):
    sys.stderr.write(time.strftime("%F %T ") + " ".join(str(x) for x in a) + "\n")
    sys.stderr.flush()


# ---------------------------------------------------------------- storage

def db():
    con = sqlite3.connect(os.path.join(CFG["data_dir"], "notes.db"), timeout=30)
    con.row_factory = sqlite3.Row
    return con


def init_db():
    os.makedirs(os.path.join(CFG["data_dir"], "audio"), exist_ok=True)
    with db_lock, db() as con:
        con.executescript("""
        CREATE TABLE IF NOT EXISTS notes (
            id TEXT PRIMARY KEY, created REAL, recorded REAL,
            kind TEXT,              -- pending | note | task | reminder | ask | empty | error
            title TEXT, text TEXT, transcript TEXT, answer TEXT,
            due REAL, done INTEGER DEFAULT 0, fired INTEGER DEFAULT 0,
            audio TEXT, error TEXT);
        CREATE TABLE IF NOT EXISTS messages (
            id INTEGER PRIMARY KEY AUTOINCREMENT, created REAL,
            text TEXT, delivered INTEGER DEFAULT 0);
        """)


def load_token():
    path = CFG["token_file"]
    if not os.path.exists(path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(secrets.token_urlsafe(24))
        os.chmod(path, 0o600)
        log("created new token in", path)
    return open(path).read().strip()


# ---------------------------------------------------------------- audio

def save_wav(note_id, body, ctype, rate=SAMPLE_RATE):
    """Store the upload as a 16 kHz mono 16-bit WAV and return (path, seconds).

    rate is the device's measured sample rate (the ESP32's ADC clock is only
    roughly 16 kHz), so the audio is resampled to exactly 16 kHz. Quiet
    recordings from the Fire's small analog mic are boosted for whisper.
    """
    path = os.path.join(CFG["data_dir"], "audio", note_id + ".wav")
    if "adpcm" in ctype:
        pcm, _ = audioop.adpcm2lin(body, 2, None)
        if rate and abs(rate - SAMPLE_RATE) > 50:
            pcm, _ = audioop.ratecv(pcm, 2, 1, int(rate), SAMPLE_RATE, None)
        peak = audioop.max(pcm, 2) if pcm else 0
        if 0 < peak < 16000:
            pcm = audioop.mul(pcm, 2, min(8.0, 23000.0 / peak))
    elif body[:4] == b"RIFF":
        tmp = path + ".in"
        with open(tmp, "wb") as f:
            f.write(body)
        with wave.open(tmp, "rb") as w:
            if w.getsampwidth() != 2 or w.getnchannels() != 1 or w.getframerate() != SAMPLE_RATE:
                os.remove(tmp)
                raise ValueError("need 16 kHz mono 16-bit WAV")
            pcm = w.readframes(w.getnframes())
        os.remove(tmp)
    else:  # raw 16-bit little-endian PCM
        pcm = body
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SAMPLE_RATE)
        w.writeframes(pcm)
    return path, len(pcm) / 2.0 / SAMPLE_RATE


whisper_lock = threading.Lock()  # two runs at once on 4 cores are slower than one after another


def transcribe(wav_path):
    with wave.open(wav_path, "rb") as w:
        secs = w.getnframes() / float(w.getframerate())
    # Greedy decoding, and an audio window sized to the clip (whisper works in
    # 30 s windows = 1500 frames; short clips don't need the full window).
    # On the Nano this is ~2.5x faster than the defaults with similar accuracy.
    audio_ctx = min(1500, int(secs * 50) + 100)
    cmd = [CFG["whisper_bin"], "-m", CFG["whisper_model"], "-f", wav_path,
           "-l", "en", "-t", "4", "-nt", "-np", "-bs", "1", "-bo", "1", "-ac", str(audio_ctx)]
    t = time.time()
    with whisper_lock:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=300)
    if p.returncode != 0:
        raise RuntimeError("whisper failed: " + p.stderr.decode("utf-8", "replace")[-300:])
    text = " ".join(p.stdout.decode("utf-8", "replace").split())
    # whisper marks silence/noise like [BLANK_AUDIO] or (wind blowing)
    text = re.sub(r"\[[^\]]*\]|\([^)]*\)", "", text).strip()
    log("transcribed %.1fs: %r" % (time.time() - t, text[:80]))
    return text


# ---------------------------------------------------------------- understanding

CLASSIFY_SCHEMA = {
    "type": "object",
    "properties": {
        "kind": {"type": "string", "enum": ["note", "task"]},
        "title": {"type": "string", "maxLength": 60},
    },
    "required": ["kind", "title"],
}


def llm(messages, schema=None, max_tokens=120):
    req = {"messages": messages, "max_tokens": max_tokens, "temperature": 0.2,
           "chat_template_kwargs": {"enable_thinking": False}}
    if schema:
        req["response_format"] = {"type": "json_schema", "json_schema": {"schema": schema}}
    r = urllib.request.urlopen(urllib.request.Request(
        CFG["llm_url"], json.dumps(req).encode(), {"Content-Type": "application/json"}),
        timeout=120)
    return json.load(r)["choices"][0]["message"]["content"].strip()


TIME_RE = re.compile(r"\b(at|by|in|tomorrow|tonight|today|monday|tuesday|wednesday|"
                     r"thursday|friday|saturday|sunday|\d{1,2}(:\d\d)?\s*(am|pm)|"
                     r"o'clock|minutes?|hours?)\b", re.I)


TASK_STARTS = ("todo", "to do", "to-do", "add ", "i need to", "i have to", "i must",
               "buy ", "call ", "email ", "pick up", "don't forget", "remember to")


def classify(text, recorded):
    """Return (kind, title, due_epoch_or_None).

    Reminders and their times come from plain rules: a 0.6B model is unreliable
    at date arithmetic. The model only decides note vs task and writes a title.
    """
    now = dt.datetime.fromtimestamp(recorded)
    lower = text.lower().strip()

    lower = re.sub(r"^(hey\s+|ok\s+|so\s+)?(can|could|would|will) you( please)?\s+", "", lower).strip(" ?.")
    is_timer = re.search(r"\b(alarm|timer)\b", lower)
    if re.match(r"^(please\s+|hey\s+)?(remind me|set a reminder|reminder)\b", lower) or \
            (is_timer and re.search(r"\b(set|start|add|create|make)\b", lower)) or \
            re.search(r"\b(add|create|make|set) an? reminder\b", lower):
        due = parse_relative(lower, now)
        title = re.sub(r"^(please\s+|hey\s+)?(remind me|set|start|add|create|make)( an?| the)?"
                       r"( reminder| alarm| timer)?(\s+(to|that|about|for))?\s*", "", lower)
        title = re.sub(r"\s*\b((in|for|after) \S+ (seconds?|secs?|minutes?|mins?|hours?)|"
                       r"\S+ (seconds?|minutes?|hours?) (from now|later)|"
                       r"at \d{1,2}(:\d\d)?\s*(a\.?m\.?|p\.?m\.?)?|tomorrow|tonight|today|now)\b", "", title).strip(" .,")
        title = re.sub(r"^(to|that|about|for)\s+", "", title)
        title = re.sub(r"^\S+ (seconds?|secs?|minutes?|mins?|hours?)$", "", title).strip()
        if not title:
            title = "Timer" if (is_timer and "timer" in lower) else "Alarm" if is_timer else "Reminder"
        title = (title[:1].upper() + title[1:])[:80]
        if due is not None:
            return "reminder", title, due
        return "task", title, None  # wanted a reminder but no time heard: keep it as a task

    prompt = (
        "Decide if this voice note is a TASK (something the speaker has to do) or a NOTE "
        "(an idea, a fact, a thought). Then write a short title of 2 to 6 words that says "
        "what it is about.\n\nVoice note: \"%s\"" % text)
    kind, title = "note", ""
    try:
        out = json.loads(llm([{"role": "user", "content": prompt}], CLASSIFY_SCHEMA))
        kind = "task" if out.get("kind") == "task" else "note"
        title = (out.get("title") or "").strip().strip(".\"'")
    except Exception as e:
        log("classify failed:", e)
    if lower.startswith(TASK_STARTS):
        kind = "task"
    if not title or title.lower() in ("note", "task", "reminder", "voice note") or len(title) > 80:
        title = " ".join(text.split()[:6]).strip(" .,")
    return kind, title, None


def parse_due(s, now):
    s = (s or "").strip()
    for fmt in ("%Y-%m-%d %H:%M", "%Y-%m-%dT%H:%M", "%Y-%m-%d %H:%M:%S"):
        try:
            d = dt.datetime.strptime(s, fmt)
            if d < now - dt.timedelta(minutes=1):
                return None
            return time.mktime(d.timetuple())
        except ValueError:
            pass
    return None


def parse_relative(lower, now):
    """'in 10 minutes', 'in 2 hours', 'at 3', 'at 3:30 pm' -> epoch, else None."""
    # "in 10 minutes", "in 30 seconds", "for 5 minutes" (timers/alarms), "2 hours from now"
    m = re.search(r"\b(?:in|for|after) (\d+|an?|one|two|three|five|ten|fifteen|twenty|thirty|forty|fifty|sixty) "
                  r"(second|seconds|sec|secs|minute|minutes|min|mins|hour|hours)\b", lower) or \
        re.search(r"\b(\d+|an?|one|two|three|five|ten|fifteen|twenty|thirty) "
                  r"(second|seconds|minute|minutes|hour|hours) (?:from now|later)\b", lower)
    if m:
        words = {"a": 1, "an": 1, "one": 1, "two": 2, "three": 3, "five": 5, "ten": 10,
                 "fifteen": 15, "twenty": 20, "thirty": 30, "forty": 40, "fifty": 50, "sixty": 60}
        n = int(m.group(1)) if m.group(1).isdigit() else words[m.group(1)]
        unit = m.group(2)
        delta = (dt.timedelta(hours=n) if unit.startswith("hour") else
                 dt.timedelta(seconds=n) if unit.startswith("sec") else dt.timedelta(minutes=n))
        return time.mktime((now + delta).timetuple())
    m = re.search(r"\bat (\d{1,2})(?::(\d\d))?\s*(a\.?m\.?|p\.?m\.?)?", lower)
    if m:
        h, mi = int(m.group(1)), int(m.group(2) or 0)
        ap = (m.group(3) or "").replace(".", "")
        if ap == "pm" and h < 12:
            h += 12
        elif ap == "am" and h == 12:
            h = 0
        elif not ap and h < 8:
            h += 12  # "at 3" during the day means 15:00
        if h > 23 or mi > 59:
            return None
        d = now.replace(hour=h, minute=mi, second=0, microsecond=0)
        if "tomorrow" in lower or d <= now:
            d += dt.timedelta(days=1)
        return time.mktime(d.timetuple())
    return None


CONVO_WINDOW_S = 10 * 60   # questions within 10 minutes of each other form a conversation
CONVO_TURNS = 2            # earlier question/answer pairs passed along
recent_turns = []          # [(time, question, answer)]


def ask_agent(question):
    """Ask ZeroClaw, with the last couple of turns of an ongoing conversation.

    ZeroClaw's single-message mode (-m) doesn't keep sessions, so recent turns
    are included in the message itself ("Not the physical one" then makes sense).
    """
    t = time.time()
    while recent_turns and t - recent_turns[-1][0] > CONVO_WINDOW_S:
        recent_turns.clear()
    message = question
    if recent_turns:
        ctx = "\n".join("Q: %s\nA: %s" % (q, a[:300]) for _, q, a in recent_turns[-CONVO_TURNS:])
        message = "Earlier in this conversation:\n%s\n\nNow: %s" % (ctx, question)
    p = subprocess.run([CFG["zeroclaw_bin"], "agent", "-a", CFG["zeroclaw_agent"], "-m", message],
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=120, cwd=HOME)
    answer = p.stdout.decode("utf-8", "replace").strip()
    if p.returncode != 0 or not answer:
        raise RuntimeError("agent failed: " + (p.stderr.decode("utf-8", "replace")[-200:] or answer))
    log("agent %.1fs%s: %r" % (time.time() - t, " (with %d earlier turns)" % len(recent_turns[-CONVO_TURNS:])
                                if recent_turns else "", answer[:80]))
    recent_turns.append((time.time(), question, answer))
    del recent_turns[:-CONVO_TURNS]
    return answer


# ---------------------------------------------------------------- rules fast path
# Simple spoken commands are answered from the database or the clock, in
# milliseconds, without the LLM. Anything else returns None and goes to the agent.

FAST_TIME = re.compile(r"\b(what('?s| is) the time|what time is it|tell me the time)\b")
FAST_DATE = re.compile(r"\b(what('?s| is) (the )?(date|day)( today)?|what day is (it|today)|today'?s date)\b")
FAST_TASKS = re.compile(r"\b(what|which|list|show|read|tell me)\b.*\b(tasks?|to-?dos?|to do list)\b")
FAST_REMINDERS = re.compile(r"\b(what|which|list|show|read|any|tell me)\b.*\breminders?\b")
FAST_CAPTURE = re.compile(r"^(please\s+)?(remind me|set a reminder|reminder|add |make a note|note that|"
                          r"take a note|remember to|i need to|todo|to do)")
# "Can you add a task to...", "could you set an alarm for 30 seconds", "create a reminder..."
FAST_CAPTURE_ANY = re.compile(r"\b(add|create|make|set|put|start)\b.{0,25}?\b(task|reminder|note|alarm|timer|to-?do)s?\b"
                              r"|\bremind me\b")


def quick_answer(question, recorded, note_id):
    q = question.lower().strip(" .?!")
    now = dt.datetime.now()
    if FAST_TIME.search(q):
        ans = "It's %s." % now.strftime("%H:%M")
    elif FAST_DATE.search(q):
        ans = "Today is %s %d %s." % (now.strftime("%A"), now.day, now.strftime("%B"))
    elif FAST_REMINDERS.search(q):
        with db() as con:
            rows = con.execute("SELECT title, due FROM notes WHERE kind = 'reminder' AND done = 0 "
                               "AND due >= ? ORDER BY due LIMIT 5", (time.time() - 60,)).fetchall()
        ans = "No upcoming reminders." if not rows else "Reminders: " + "; ".join(
            "%s at %s" % (r["title"], time.strftime("%a %H:%M", time.localtime(r["due"]))) for r in rows) + "."
    elif FAST_TASKS.search(q):
        with db() as con:
            rows = con.execute("SELECT title FROM notes WHERE kind IN ('task','reminder') AND done = 0 "
                               "ORDER BY COALESCE(due, recorded) LIMIT 6").fetchall()
        ans = "No open tasks." if not rows else "%d open: %s." % (len(rows), "; ".join(r["title"] for r in rows))
    elif FAST_CAPTURE.match(q) or FAST_CAPTURE_ANY.search(q):
        # "remind me..." / "add ..." spoken as a question: file it like a note instead
        kind, title, due = classify(question, recorded)
        update_note(note_id, kind=kind, title=title, text=question, transcript=question, due=due)
        if kind == "reminder":
            ans = "Reminder set: %s, %s." % (title, time.strftime("%a %H:%M", time.localtime(due)))
        else:
            ans = "Saved as a %s: %s." % (kind, title)
        log("fast path filed %s as %s" % (note_id[:8], kind))
        return ans
    else:
        return None
    update_note(note_id, transcript=question, text=question, title=question[:60], answer=ans)
    log("fast path answered: %r" % ans[:80])
    return ans


# ---------------------------------------------------------------- processing

def update_note(note_id, **fields):
    cols = ", ".join("%s = ?" % k for k in fields)
    with db_lock, db() as con:
        con.execute("UPDATE notes SET %s WHERE id = ?" % cols, list(fields.values()) + [note_id])


def process_note(note_id):
    with db() as con:
        row = con.execute("SELECT * FROM notes WHERE id = ?", (note_id,)).fetchone()
    try:
        text = transcribe(row["audio"])
        if not text:
            update_note(note_id, kind="empty", transcript="", title="(nothing heard)")
            return
        kind, title, due = classify(text, row["recorded"])
        update_note(note_id, kind=kind, title=title, text=text, transcript=text, due=due)
        log("filed %s as %s: %s%s" % (note_id[:8], kind, title,
                                     " @ " + time.strftime("%F %H:%M", time.localtime(due)) if due else ""))
    except Exception as e:
        log("note failed:", traceback.format_exc())
        update_note(note_id, kind="error", error=str(e)[:300])
    export_markdown(row["recorded"])


def worker():
    while True:
        note_id = jobs.get()
        try:
            process_note(note_id)
        finally:
            jobs.task_done()


def export_markdown(day_epoch):
    """Rewrite ~/fire-notes/YYYY-MM-DD.md for the day of day_epoch."""
    day = dt.date.fromtimestamp(day_epoch)
    start = time.mktime(day.timetuple())
    end = start + 86400
    with db() as con:
        rows = con.execute("SELECT * FROM notes WHERE recorded >= ? AND recorded < ? "
                           "AND kind IN ('note','task','reminder','ask') ORDER BY recorded",
                           (start, end)).fetchall()
    out = ["# %s" % day.isoformat(), ""]

    def hm(e):
        return time.strftime("%H:%M", time.localtime(e))

    sections = [("Reminders", "reminder"), ("Tasks", "task"), ("Notes", "note"), ("Questions", "ask")]
    for heading, kind in sections:
        items = [r for r in rows if r["kind"] == kind]
        if not items:
            continue
        out += ["## " + heading, ""]
        for r in items:
            if kind in ("task", "reminder"):
                due = " (due %s)" % time.strftime("%a %H:%M", time.localtime(r["due"])) if r["due"] else ""
                out.append("- [%s] **%s**%s: %s" % ("x" if r["done"] else " ", r["title"], due, r["text"]))
            elif kind == "ask":
                out.append("- %s **Q:** %s  \n  **A:** %s" % (hm(r["recorded"]), r["transcript"], r["answer"] or ""))
            else:
                out.append("- %s **%s**: %s" % (hm(r["recorded"]), r["title"], r["text"]))
        out.append("")
    path = os.path.join(CFG["data_dir"], day.isoformat() + ".md")
    with open(path + ".tmp", "w") as f:
        f.write("\n".join(out) + "\n")
    os.replace(path + ".tmp", path)


# ---------------------------------------------------------------- HTTP

class ThreadingServer(socketserver.ThreadingMixIn, HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


PAGE = """<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Fire notes</title><style>
body{font-family:system-ui,sans-serif;max-width:720px;margin:0 auto;padding:16px;background:#fafafa;color:#222}
h1{font-size:1.4em}h2{font-size:1.05em;margin-top:1.6em;color:#555;text-transform:uppercase;letter-spacing:.05em}
.item{background:#fff;border:1px solid #e3e3e3;border-radius:8px;padding:10px 12px;margin:8px 0}
.meta{color:#888;font-size:.85em}.done{opacity:.5;text-decoration:line-through}
button{border:1px solid #ccc;background:#fff;border-radius:6px;padding:4px 10px;cursor:pointer;float:right}
@media (prefers-color-scheme:dark){body{background:#151515;color:#ddd}.item{background:#202020;border-color:#333}button{background:#2a2a2a;color:#ddd;border-color:#444}}
</style></head><body><h1>Fire notes</h1>%s</body></html>"""


class Handler(BaseHTTPRequestHandler):
    token = ""
    server_version = "fire-companion/1"

    # -- helpers
    def send_json(self, code, obj):
        data = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def authed(self, allow_cookie=False):
        if secrets.compare_digest(self.headers.get("X-Token", ""), self.token):
            return True
        if allow_cookie:
            cookie = self.headers.get("Cookie", "")
            m = re.search(r"fire_token=([^;]+)", cookie)
            if m and secrets.compare_digest(m.group(1), self.token):
                return True
        return False

    def body(self, limit):
        n = int(self.headers.get("Content-Length", 0))
        if n > limit:
            raise ValueError("body too large")
        return self.rfile.read(n)

    def log_message(self, fmt, *args):
        log("http", self.address_string(), fmt % args)

    # -- routes
    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = urllib.parse.parse_qs(u.query)
        if u.path == "/health":
            return self.send_json(200, {"ok": True, "queue": jobs.qsize()})
        if u.path == "/api/sync":
            if not self.authed():
                return self.send_json(401, {"error": "bad token"})
            return self.send_json(200, sync_payload())
        if u.path == "/":
            t = q.get("t", [""])[0]
            if t and secrets.compare_digest(t, self.token):
                self.send_response(303)
                self.send_header("Set-Cookie", "fire_token=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=31536000" % t)
                self.send_header("Location", "/")
                self.end_headers()
                return
            if not self.authed(allow_cookie=True):
                return self.send_json(401, {"error": "open /?t=<token> once to sign in"})
            data = (PAGE % render_page()).encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        self.send_json(404, {"error": "not found"})

    def do_POST(self):
        u = urllib.parse.urlparse(self.path)
        q = urllib.parse.parse_qs(u.query)
        m = re.match(r"^/tasks/([\w-]+)/toggle$", u.path)
        if m:
            if not self.authed(allow_cookie=True):
                return self.send_json(401, {"error": "bad token"})
            toggle_done(m.group(1))
            self.send_response(303)
            self.send_header("Location", "/")
            self.end_headers()
            return
        if not self.authed():
            return self.send_json(401, {"error": "bad token"})
        try:
            if u.path == "/api/notes":
                return self.post_note(q)
            if u.path == "/api/ack":
                ack(json.loads(self.body(65536) or b"{}"))
                return self.send_json(200, {"ok": True})
            if u.path == "/api/notify":
                text = self.body(4096).decode("utf-8", "replace").strip()
                if not text:
                    return self.send_json(400, {"error": "empty"})
                with db_lock, db() as con:
                    cur = con.execute("INSERT INTO messages (created, text) VALUES (?, ?)", (time.time(), text[:500]))
                return self.send_json(200, {"id": cur.lastrowid})
        except Exception as e:
            log("POST failed:", traceback.format_exc())
            return self.send_json(500, {"error": str(e)[:300]})
        self.send_json(404, {"error": "not found"})

    def post_note(self, q):
        kind = q.get("kind", ["note"])[0]
        note_id = q.get("id", [""])[0] or str(uuid.uuid4())
        if not re.match(r"^[\w-]{8,64}$", note_id):
            return self.send_json(400, {"error": "bad id"})
        recorded = float(q.get("recorded", [time.time()])[0] or time.time())
        if recorded < 1.6e9:  # device clock not set yet
            recorded = time.time()
        with db() as con:
            existing = con.execute("SELECT * FROM notes WHERE id = ?", (note_id,)).fetchone()
        if existing:  # upload retried after a lost reply: don't file it twice
            self.body(CFG["max_audio_bytes"])
            return self.send_json(200, {"id": note_id, "status": "duplicate",
                                        "question": existing["transcript"], "answer": existing["answer"]})
        body = self.body(CFG["max_audio_bytes"])
        try:
            rate = float(self.headers.get("X-Sample-Rate", SAMPLE_RATE))
        except ValueError:
            rate = SAMPLE_RATE
        wav, secs = save_wav(note_id, body, self.headers.get("Content-Type", ""), rate)
        log("received %s %s (%.1fs audio)" % (kind, note_id[:8], secs))
        with db_lock, db() as con:
            con.execute("INSERT INTO notes (id, created, recorded, kind, audio) VALUES (?, ?, ?, ?, ?)",
                        (note_id, time.time(), recorded, "pending" if kind != "ask" else "ask", wav))
        if kind != "ask":
            jobs.put(note_id)
            return self.send_json(202, {"id": note_id, "status": "queued", "seconds": round(secs, 1)})
        question = transcribe(wav)
        if not question:
            update_note(note_id, kind="empty", transcript="")
            return self.send_json(200, {"id": note_id, "question": "", "answer": "I didn't catch that."})
        answer = quick_answer(question, recorded, note_id)
        if answer is not None:  # handled by rules: no model needed
            export_markdown(recorded)
            return self.send_json(200, {"id": note_id, "question": question, "answer": answer})
        try:
            answer = ask_agent(question)
        except Exception as e:
            log("agent error:", e)
            answer = "Sorry, the assistant isn't responding right now."
        update_note(note_id, transcript=question, text=question, title=question[:60], answer=answer)
        export_markdown(recorded)
        return self.send_json(200, {"id": note_id, "question": question, "answer": answer})


def sync_payload():
    now = time.time()
    with db() as con:
        rem = con.execute("SELECT id, title, text, due FROM notes WHERE kind = 'reminder' AND done = 0 "
                          "AND fired = 0 AND due <= ? ORDER BY due LIMIT 8", (now + 86400,)).fetchall()
        msgs = con.execute("SELECT id, text, created FROM messages WHERE delivered = 0 "
                           "ORDER BY id LIMIT 8").fetchall()
        tasks = con.execute("SELECT id, title FROM notes WHERE kind IN ('task','reminder') AND done = 0 "
                            "ORDER BY COALESCE(due, recorded) LIMIT 10").fetchall()
    return {
        "now": int(now),
        "utc_offset": int(dt.datetime.now().astimezone().utcoffset().total_seconds()),
        "reminders": [{"id": r["id"], "at": int(r["due"]), "text": r["title"] or r["text"]} for r in rem],
        "messages": [{"id": m["id"], "text": m["text"]} for m in msgs],
        "tasks": [{"id": t["id"], "text": t["title"]} for t in tasks],
    }


def ack(data):
    with db_lock, db() as con:
        for mid in data.get("messages", []):
            con.execute("UPDATE messages SET delivered = 1 WHERE id = ?", (int(mid),))
        for rid in data.get("reminders", []):
            con.execute("UPDATE notes SET fired = 1 WHERE id = ?", (str(rid),))
        for tid in data.get("done", []):
            con.execute("UPDATE notes SET done = 1 WHERE id = ?", (str(tid),))


def toggle_done(note_id):
    with db_lock, db() as con:
        con.execute("UPDATE notes SET done = 1 - done WHERE id = ?", (note_id,))
        row = con.execute("SELECT recorded FROM notes WHERE id = ?", (note_id,)).fetchone()
    if row:
        export_markdown(row["recorded"])


def render_page():
    with db() as con:
        rows = con.execute("SELECT * FROM notes WHERE kind IN ('note','task','reminder','ask','pending','error') "
                           "ORDER BY recorded DESC LIMIT 200").fetchall()
    e = html.escape

    def when(t):
        return time.strftime("%a %d %b %H:%M", time.localtime(t))

    parts = []
    groups = [("Open tasks and reminders", lambda r: r["kind"] in ("task", "reminder") and not r["done"]),
              ("Notes", lambda r: r["kind"] == "note"),
              ("Questions", lambda r: r["kind"] == "ask"),
              ("Processing", lambda r: r["kind"] in ("pending", "error")),
              ("Done", lambda r: r["kind"] in ("task", "reminder") and r["done"])]
    for heading, pred in groups:
        items = [r for r in rows if pred(r)]
        if not items:
            continue
        parts.append("<h2>%s</h2>" % heading)
        for r in items:
            btn = ""
            if r["kind"] in ("task", "reminder"):
                btn = ('<form method="post" action="/tasks/%s/toggle"><button>%s</button></form>'
                       % (e(r["id"]), "Undo" if r["done"] else "Done"))
            due = " · due %s" % when(r["due"]) if r["due"] else ""
            body = e(r["text"] or r["error"] or "transcribing…")
            if r["kind"] == "ask":
                body = "<b>Q:</b> %s<br><b>A:</b> %s" % (e(r["transcript"] or ""), e(r["answer"] or ""))
            parts.append('<div class="item%s">%s<b>%s</b><div>%s</div><div class="meta">%s%s</div></div>'
                         % (" done" if r["done"] else "", btn, e(r["title"] or ""), body, when(r["recorded"]), due))
    return "".join(parts) or "<p>No notes yet. Hold button A on the Fire and speak.</p>"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--listen", default=CFG["listen"])
    a = ap.parse_args()
    init_db()
    Handler.token = load_token()
    threading.Thread(target=worker, daemon=True).start()
    with db() as con:  # finish anything left half-done by a restart
        for r in con.execute("SELECT id FROM notes WHERE kind = 'pending'"):
            jobs.put(r["id"])
    host, port = a.listen.rsplit(":", 1)
    log("listening on", a.listen)
    ThreadingServer((host, int(port)), Handler).serve_forever()


if __name__ == "__main__":
    main()
