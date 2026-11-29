#!/bin/bash
# Install the fire-companion server on a Jetson Nano, run from this PC.
#
#   server/install-on-jetson.sh <user>@<jetson-ip> [time-zone]
#
# Expects ~/.local/bin/llama-server and ~/.local/bin/whisper-cli on the Jetson
# (see tools/cross-build.sh) and ZeroClaw in ~/zeroclaw (see README).
# Downloads the models if missing, copies the server, and installs the cron
# entries that start everything at boot and restart anything that stops.
set -euo pipefail
J=${1:?usage: install-on-jetson.sh <user>@<jetson-ip> [time-zone]}
TZNAME=${2:-UTC}
HERE=$(cd "$(dirname "$0")" && pwd)

ssh "$J" 'mkdir -p ~/fire-companion ~/models'
scp -q "$HERE"/fire_server.py "$HERE"/prompt_relay.py "$HERE"/ensure-running.sh "$HERE"/restart-server.sh \
  "$HERE"/restart-relay.sh "$HERE"/stop-all.sh "$HERE"/test-agent.sh "$HERE"/test_classify.py \
  "$HERE"/compare-models.sh "$J":fire-companion/
ssh "$J" "TZNAME='$TZNAME' bash -s" <<'EOF'
set -e
chmod +x ~/fire-companion/*.sh
[ -f ~/fire-companion/local.env ] || echo "FIRE_TZ=$TZNAME" > ~/fire-companion/local.env
cd ~/models
get() { [ -s "$1" ] || wget -q --show-progress -c -O "$1" "$2"; }
get Qwen3-1.7B-Q4_0.gguf https://huggingface.co/unsloth/Qwen3-1.7B-GGUF/resolve/main/Qwen3-1.7B-Q4_0.gguf
get ggml-base.en.bin https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en.bin
(crontab -l 2>/dev/null | grep -v ensure-running.sh
 echo '@reboot sleep 20 && $HOME/fire-companion/ensure-running.sh'
 echo '*/5 * * * * $HOME/fire-companion/ensure-running.sh') | crontab -
~/fire-companion/ensure-running.sh
echo "Installed. Token for the Fire: ~/fire-companion/token (created on first start)."
EOF
