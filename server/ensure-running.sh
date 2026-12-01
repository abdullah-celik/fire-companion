#!/bin/bash
# Start the model server, prompt relay and voice server on the Jetson if they
# aren't running. Safe to run any time; cron runs it at boot and every 5 minutes.
#   @reboot      ~/fire-companion/ensure-running.sh
#   */5 * * * *  ~/fire-companion/ensure-running.sh
MODELS=$HOME/models
REL=$HOME/fire-companion
LOG=$REL/ensure-running.log
MODEL=Qwen3-1.7B-Q4_0.gguf

# Local settings (not in git): FIRE_TZ, optional ANTHROPIC_API_KEY / CLAUDE_MODEL.
set -a; [ -f "$REL/local.env" ] && . "$REL/local.env"; set +a

stamp() { echo "$(date '+%F %T') $*" >> "$LOG"; }

# While testing other models/settings, `touch ~/fire-companion/maintenance` stops
# this script from (re)starting anything.
[ -f "$REL/maintenance" ] && exit 0

if ! wget -q -T 5 -O /dev/null http://127.0.0.1:8080/health; then
  if pgrep -x llama-server > /dev/null; then
    stamp "llama-server running but not healthy yet (loading?)"
  else
    stamp "starting llama-server ($MODEL)"
    mkdir -p "$MODELS/slots"
    # -np 1: one slot, so the cached prefix is always in slot 0
    # --cache-ram 256: the default host prompt cache (8 GB) is twice this board's RAM
    # --slot-save-path: lets the relay save/restore the processed system+tools prefix
    cd "$MODELS" && nohup "$HOME/.local/bin/llama-server" -m "$MODEL" \
      --host 127.0.0.1 --port 8080 -c 4096 -np 1 -t 4 --jinja --alias qwen3-1.7b \
      --cache-ram 256 --slot-save-path "$MODELS/slots" \
      > "$MODELS/llama-server.log" 2>&1 < /dev/null &
    # a fresh llama-server has an empty cache: restart the relay so it restores the prefix
    pkill -f 'python3 .*prompt_relay' && stamp "restarting relay to restore the prefix"
  fi
fi

if ! pgrep -f 'python3 .*prompt_relay' > /dev/null; then
  stamp "starting prompt relay"
  nohup python3 "$REL/prompt_relay.py" --listen 127.0.0.1:8082 \
    --upstream http://127.0.0.1:8080 >> "$REL/relay.log" 2>&1 < /dev/null &
fi

if ! pgrep -f 'python3 .*fire_server' > /dev/null; then
  stamp "starting fire voice server"
  TZ=${FIRE_TZ:-UTC} nohup python3 "$REL/fire_server.py" --listen 0.0.0.0:8765 \
    >> "$REL/fire_server.log" 2>&1 < /dev/null &
fi

# keep the logs small (rewrite in place: the running services keep writing to the same file)
for f in "$LOG" "$REL/relay.log" "$REL/fire_server.log"; do
  if [ -f "$f" ] && [ "$(wc -l < "$f")" -gt 2000 ]; then
    tail -n 1000 "$f" > "$f.tmp" && cat "$f.tmp" > "$f" && rm -f "$f.tmp"
  fi
done
exit 0
