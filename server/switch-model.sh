#!/bin/bash
# Restart llama-server on :8080 with another model and/or extra flags, then the
# relay (which restores or rebuilds the cached prefix for that model).
#   switch-model.sh <model.gguf> [extra llama-server flags...]
# e.g. switch-model.sh Qwen3-1.7B-pure-Q4_0.gguf -ctk q8_0 -ctv q8_0 -fa on
# Use with ~/fire-companion/maintenance present, or cron will put the default back.
MODEL=${1:?usage: switch-model.sh <model.gguf> [flags]}; shift
cd "$HOME/models" || exit 1
[ -f "$MODEL" ] || { echo "no such model: $MODEL"; exit 1; }
pkill -x llama-server; sleep 2
mkdir -p slots
nohup "$HOME/.local/bin/llama-server" -m "$MODEL" --host 127.0.0.1 --port 8080 \
  -c 4096 -np 1 -t 4 --jinja --cache-ram 256 --slot-save-path "$HOME/models/slots" "$@" \
  > "$HOME/models/llama-server.log" 2>&1 < /dev/null &
for i in $(seq 1 90); do wget -qO- http://127.0.0.1:8080/health >/dev/null 2>&1 && break; sleep 2; done
wget -qO- http://127.0.0.1:8080/health >/dev/null 2>&1 || { echo "llama-server failed:"; tail -5 "$HOME/models/llama-server.log"; exit 1; }
bash "$HOME/fire-companion/restart-relay.sh" > /dev/null
# wait for the relay to restore or build the prefix
for i in $(seq 1 90); do
  tail -3 "$HOME/fire-companion/relay.log" | grep -qE "restored prefix|built and saved|warm-up failed" && break; sleep 2
done
echo "now serving $MODEL $*"
tail -1 "$HOME/fire-companion/relay.log"
