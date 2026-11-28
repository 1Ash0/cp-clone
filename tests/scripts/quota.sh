#!/usr/bin/env bash
# Fair-share quotas, end to end: the spec's example on one 4-core worker.
#   mdot runs a 3-core job (75% of the cluster) and has a 2-core job queued
#   kaush submits a 1-core job: it starts at once, mdot's queued job is skipped,
#   and the skip is logged exactly once
#   mdot's queued job only runs after his big job has ended
#
#   make && make tests && bash tests/scripts/quota.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19400}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x spin 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/spin "$BIN/" && chmod 755 "$BIN/spin"

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 4 -ram 1024 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 & PIDS+=($!)
sleep 1

( sleep 0.3; echo "submit $BIN/spin -cores 3 -ram 100 -time 5 -prio 2"   # job 1: mdot, takes 3 of 4 cores
  echo "submit ls -cores 2 -ram 100 -time 5 -prio 2"                       # job 2: mdot, has to wait
  sleep 8; echo "exit" ) | ./client -user mdot -discovery-port "$DPORT" >"$OUT/mdot.log" 2>&1 & PIDS+=($!)

( sleep 1.5; echo "submit ls -cores 1 -ram 100 -time 5 -prio 2"           # job 3: kaush
  sleep 7; echo "exit" ) | ./client -user kaush -discovery-port "$DPORT" >"$OUT/kaush.log" 2>&1 & PIDS+=($!)

sleep 9.5

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
check "mdot's big job runs"                "$OUT/mdot.log"  "Job 1 RUNNING on Worker 1001"
check "kaush's small job starts at once"   "$OUT/kaush.log" "Job 3 RUNNING on Worker 1001"
check "and completes"                      "$OUT/kaush.log" "Job 3 COMPLETED successfully"
n=$(grep -c "Skipping Job 2 (user mdot, quota exceeded) in favor of Job 3 (user kaush)" "$OUT/scheduler.log")
if [ "$n" = 1 ]; then echo "ok   the skip is logged exactly once"; else echo "FAIL the skip was logged $n times"; fail=1; fi
check "mdot's queued job runs eventually"  "$OUT/mdot.log"  "Job 2 RUNNING on Worker 1001"

# order: kaush's job must start before mdot's second job does
k=$(grep -n 'Job 3 QUEUED -> RUNNING' "$OUT/scheduler.log" | head -1 | cut -d: -f1)
m=$(grep -n 'Job 2 QUEUED -> RUNNING' "$OUT/scheduler.log" | head -1 | cut -d: -f1)
if [ -n "$k" ] && [ -n "$m" ] && [ "$k" -lt "$m" ]; then echo "ok   kaush's job started before mdot's second job"; else echo "FAIL start order ($k $m)"; fail=1; fi

[ "$fail" = 0 ] || { for f in scheduler mdot kaush; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
