#!/bin/bash
# Ask the same questions to a second model on a temporary server (port 8090),
# using the relay's system prompt, and time each answer. Leaves the live
# server on :8080 alone.  Usage: compare-models.sh <model.gguf> "question" ...
MODEL=$1; shift
cd ~/models
~/.local/bin/llama-server -m "$MODEL" --host 127.0.0.1 --port 8090 -c 2048 -np 1 -t 4 \
  --jinja > /tmp/compare-llama.log 2>&1 < /dev/null &
PID=$!
for i in $(seq 1 60); do wget -qO- http://127.0.0.1:8090/health >/dev/null 2>&1 && break; sleep 1; done
python3 - "$@" <<'EOF'
import json, sys, time, urllib.request
import os; sys.path.insert(0, os.path.expanduser("~/fire-companion"))
from prompt_relay import SYSTEM_PROMPT
for q in sys.argv[1:]:
    body = {"messages": [{"role": "system", "content": SYSTEM_PROMPT}, {"role": "user", "content": q}],
            "max_tokens": 120, "chat_template_kwargs": {"enable_thinking": False}}
    t = time.time()
    r = json.load(urllib.request.urlopen(urllib.request.Request(
        "http://127.0.0.1:8090/v1/chat/completions", json.dumps(body).encode(),
        {"Content-Type": "application/json"}), timeout=300))
    print("%5.1fs  %s\n       -> %s" % (time.time() - t, q, r["choices"][0]["message"]["content"].strip()))
EOF
kill $PID
