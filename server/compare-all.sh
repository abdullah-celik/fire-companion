#!/bin/bash
# Benchmark speed (llama-bench) and agent quality (eval-agent.sh) for several
# model/setting combinations, then put the default back.
# Results: ~/fire-companion/eval/bench.txt and ~/fire-companion/eval/<label>.txt
REL=$HOME/fire-companion
cd "$HOME/models" || exit 1
touch "$REL/maintenance"
mkdir -p "$REL/eval"

# 1. raw speed, nothing else running. pp768 ~ the cached agent prefix, tg64 a short answer.
pkill -x llama-server; sleep 2
B="$REL/eval/bench.txt"; : > "$B"
bench() { echo "== $*" >> "$B"; "$HOME/.local/bin/llama-bench" -t 4 -r 2 -p 768 -n 64 "$@" -o md 2>/dev/null \
            | grep -E "^\|" >> "$B"; }
bench -m Qwen3-1.7B-Q4_0.gguf
bench -m Qwen3-1.7B-pure-Q4_0.gguf
bench -m Qwen3-1.7B-pure-Q4_0.gguf -fa 1 -ctk q8_0 -ctv q8_0
bench -m LFM2.5-1.2B-Instruct-QAD-Q4_0.gguf
bench -m LFM3-1.7B-QAD-Q4_0.gguf
echo "bench done" >> "$B"

# 2. full agent runs with tools
run() { label=$1; shift; bash "$REL/switch-model.sh" "$@" >> "$REL/eval/switch.log" 2>&1; bash "$REL/eval-agent.sh" "$label"; }
run B-qwen3-pure-q4_0      Qwen3-1.7B-pure-Q4_0.gguf
run C-qwen3-pure-q8kv      Qwen3-1.7B-pure-Q4_0.gguf -fa on -ctk q8_0 -ctv q8_0
run D-lfm2.5-1.2b          LFM2.5-1.2B-Instruct-QAD-Q4_0.gguf
run E-lfm3-1.7b            LFM3-1.7B-QAD-Q4_0.gguf

# 3. back to the default
pkill -x llama-server; sleep 2
rm -f "$REL/maintenance"
bash "$REL/ensure-running.sh"
echo "ALL DONE" >> "$B"
