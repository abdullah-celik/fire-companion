#!/bin/bash
# Start the model server and prompt relay on the Jetson if they aren't running.
# Safe to run any time; cron runs it at boot and every 5 minutes.
#   @reboot      ~/fire-companion/ensure-running.sh
#   */5 * * * *  ~/fire-companion/ensure-running.sh
MODELS=$HOME/models
REL=$HOME/fire-companion
LOG=$REL/ensure-running.log
MODEL=Qwen3-1.7B-Q4_0.gguf

stamp() { echo "$(date '+%F %T') $*" >> "$LOG"; }

if ! wget -q -T 5 -O /dev/null http://127.0.0.1:8080/health; then
  if pgrep -x llama-server > /dev/null; then
    stamp "llama-server running but not healthy yet (loading?)"
  else
    stamp "starting llama-server ($MODEL)"
    cd "$MODELS" && nohup "$HOME/.local/bin/llama-server" -m "$MODEL" \
      --host 127.0.0.1 --port 8080 -c 4096 -np 1 -t 4 --jinja --alias qwen3-1.7b \
      > "$MODELS/llama-server.log" 2>&1 < /dev/null &
  fi
fi

if ! pgrep -f 'python3 .*prompt_relay' > /dev/null; then
  stamp "starting prompt relay"
  nohup python3 "$REL/prompt_relay.py" --listen 127.0.0.1:8082 \
    --upstream http://127.0.0.1:8080 > "$REL/relay.log" 2>&1 < /dev/null &
fi

if ! pgrep -f 'python3 .*fire_server' > /dev/null; then
  stamp "starting fire voice server"
  [ -f "$REL/local.env" ] && . "$REL/local.env"
  TZ=${FIRE_TZ:-UTC} nohup python3 "$REL/fire_server.py" --listen 0.0.0.0:8765 \
    >> "$REL/fire_server.log" 2>&1 < /dev/null &
fi

# keep the log small
[ -f "$LOG" ] && tail -n 200 "$LOG" > "$LOG.tmp" && mv "$LOG.tmp" "$LOG"
exit 0
