#!/bin/bash
# Send a few messages to the ZeroClaw "jetson" agent and time each one.
cd ~
for q in "$@"; do
  s=$(date +%s.%N)
  timeout 120 ~/zeroclaw/zeroclaw agent -a jetson -m "$q" < /dev/null 2>&1 | tail -4
  echo "  -> $(python3 -c "print(round($(date +%s.%N) - $s, 1))") s"
done
grep -E 'prompt eval time|        eval time' ~/models/llama-server.log | tail -$((2 * $#)) \
  | sed -E 's/.*\| (prompt eval|       eval)/\1/' | cut -c1-120
