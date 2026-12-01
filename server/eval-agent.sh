#!/bin/bash
# Run the question set through the full agent (ZeroClaw -> relay -> llama-server,
# with real tool execution) and record answer, time and tools used.
#   eval-agent.sh <label>     -> ~/fire-companion/eval/<label>.txt
# Clears the locker-number memory first so runs are comparable.
LABEL=${1:?usage: eval-agent.sh <label>}
REL=$HOME/fire-companion
OUT=$REL/eval/$LABEL.txt
mkdir -p "$REL/eval"
Z=$HOME/zeroclaw/zeroclaw
$Z memory clear --key locker --yes > /dev/null 2>&1
: > "$OUT"
pass=0; total=0; tsum=0
while IFS= read -r line; do
  case "$line" in ''|'#'*) continue;; esac
  q=$(echo "$line" | awk -F' \\|\\| ' '{print $1}')
  want_tool=$(echo "$line" | awk -F' \\|\\| ' '{print $2}')
  must=$(echo "$line" | awk -F' \\|\\| ' '{print $3}')
  mark=$(wc -l < "$REL/relay.log")
  s=$(date +%s.%N)
  ans=$(cd ~ && timeout 180 "$Z" agent -a jetson -m "$q" < /dev/null 2>&1 | grep -v '^\s*$' | tail -3 | tr '\n' ' ')
  dt=$(python3 -c "print(round($(date +%s.%N) - $s, 1))")
  tools=$(tail -n +$((mark + 1)) "$REL/relay.log" | grep -o 'tool_call [a-z_,]*' | sed 's/tool_call //' | tr '\n' ',' | sed 's/,$//')
  ok=1
  [ -n "$want_tool" ] && [ "$want_tool" != "-" ] && ! echo "$tools" | grep -q "$want_tool" && ok=0
  [ -n "$must" ] && [ "$must" != "-" ] && ! echo "$ans" | grep -qi "$must" && ok=0
  total=$((total + 1)); pass=$((pass + ok)); tsum=$(python3 -c "print($tsum + $dt)")
  printf '%s %5ss [%s] %s\n    -> %s\n' "$([ $ok = 1 ] && echo PASS || echo FAIL)" "$dt" "${tools:-no tool}" "$q" "$ans" >> "$OUT"
done < "$REL/eval-questions.txt"
echo "SUMMARY $LABEL: $pass/$total passed, total ${tsum}s, avg $(python3 -c "print(round($tsum/$total,1))")s" >> "$OUT"
tail -1 "$OUT"
