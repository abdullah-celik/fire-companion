#!/bin/bash
# Restart the fire voice server on the Jetson (port 8765).
pkill -f 'python3 .*fire_server' || true
sleep 1
REL=$HOME/fire-companion
[ -f "$REL/local.env" ] && . "$REL/local.env"
TZ=${FIRE_TZ:-UTC} nohup python3 "$REL/fire_server.py" --listen 0.0.0.0:8765 \
  >> "$REL/fire_server.log" 2>&1 < /dev/null &
for i in $(seq 1 10); do
  wget -qO- http://127.0.0.1:8765/health 2>/dev/null && { echo; exit 0; }
  sleep 1
done
echo "server did not come up"; tail -5 "$REL/fire_server.log"; exit 1
