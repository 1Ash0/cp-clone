#!/usr/bin/env bash
# Load-aware choice, end to end. Two equal workers; job 1 starts on one of them,
# so when job 2 arrives the other is idle and the first is not: job 2 must go to
# the idle one, and the scheduler log must say why.
#
#   make && make tests && bash tests/scripts/loadaware.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-18600}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x spin 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/spin "$BIN/" && chmod 755 "$BIN/spin"

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
for n in 1 2; do
    env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 2 -ram 512 -discovery-port "$DPORT" >"$OUT/worker$n.log" 2>&1 & PIDS+=($!)
done
sleep 1

( echo "submit $BIN/spin -cores 1 -ram 100 -time 4 -prio 2"
  echo "submit $BIN/spin -cores 1 -ram 100 -time 4 -prio 2"
  sleep 3
  echo "exit" ) | ./client -user la -discovery-port "$DPORT" >"$OUT/client.log" 2>&1 & PIDS+=($!)
sleep 5

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
w1=$(grep -o 'Job 1 RUNNING on Worker [0-9]*' "$OUT/client.log" | awk '{print $6}')
w2=$(grep -o 'Job 2 RUNNING on Worker [0-9]*' "$OUT/client.log" | awk '{print $6}')

check "both jobs started"                 "$OUT/client.log" "Job 2 RUNNING"
if [ -n "$w1" ] && [ -n "$w2" ] && [ "$w1" != "$w2" ]; then echo "ok   the jobs went to different workers ($w1 and $w2)"
else echo "FAIL both jobs went to worker '$w1' / '$w2'"; fail=1; fi
check "the log says why job 2 went where it did" "$OUT/scheduler.log" "Job 2 -> Worker [0-9]* (chosen over [0-9]*: idle vs busy)"

[ "$fail" = 0 ] || { for f in scheduler client; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
