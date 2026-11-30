#!/bin/bash
# Restart the prompt relay on the Jetson (127.0.0.1:8082 -> llama-server :8080).
REL=$HOME/fire-companion
set -a; [ -f "$REL/local.env" ] && . "$REL/local.env"; set +a
pkill -f 'python3 .*prompt_relay' || true
sleep 1
nohup python3 "$REL/prompt_relay.py" --listen 127.0.0.1:8082 \
  --upstream http://127.0.0.1:8080 >> "$REL/relay.log" 2>&1 < /dev/null &
for i in $(seq 1 10); do
  wget -qO- http://127.0.0.1:8082/health 2>/dev/null && { echo; exit 0; }
  sleep 1
done
echo "relay did not come up"; tail -5 "$REL/relay.log"; exit 1
