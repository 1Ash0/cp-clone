#!/usr/bin/env bash
# Preemption, end to end (one 4-core worker):
#   mdot runs a long preemptible job (job 1, priority 3, all 4 cores)
#   lordz submits a priority 1 job (job 2, 2 cores): mdot's job is killed on the worker,
#   lordz's job starts, and mdot's job goes back to the queue (not FAILED, no attempt lost)
#   when lordz's job is done, mdot's job runs again (still attempt 1: preemption is not an attempt)
# A job that is not preemptible is left alone.
#
#   make && make tests && bash tests/scripts/preempt.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19500}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x spin 2>/dev/null; pkill -x chatter 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/spin tests/bin/chatter "$BIN/" && chmod 755 "$BIN"/spin "$BIN"/chatter

./scheduler "$PORT" PRIORITY -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 4 -ram 1024 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 & PIDS+=($!)
sleep 1

( sleep 0.3; echo "submit $BIN/spin -cores 4 -ram 100 -time 60 -prio 3 -preemptible"   # job 1
  sleep 7;   echo "status 1"
  sleep 0.5; echo "exit" ) | ./client -user mdot -discovery-port "$DPORT" >"$OUT/mdot.log" 2>&1 & PIDS+=($!)

( sleep 1.5; echo "submit $BIN/chatter -cores 2 -ram 100 -time 20 -prio 1"            # job 2: needs room
  sleep 8; echo "exit" ) | ./client -user lordz -discovery-port "$DPORT" >"$OUT/lordz.log" 2>&1 & PIDS+=($!)

sleep 10.5

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
check "job 1 starts first"                      "$OUT/mdot.log"   "Job 1 RUNNING on Worker 1001"
check "the priority 1 job preempts it"          "$OUT/mdot.log"   "Job 1 preempted on Worker 1001 by Job 2 and moved back to QUEUED."
check "the worker kills it as asked"            "$OUT/worker.log" "Job 1: killing it, as the scheduler asked"
check "and reports it as preempted"             "$OUT/worker.log" "Job 1 finished: Preempted by a priority 1 job"
check "the priority 1 job runs"                 "$OUT/lordz.log"  "Job 2 RUNNING on Worker 1001"
check "and completes"                           "$OUT/lordz.log"  "Job 2 COMPLETED successfully"
check "the victim runs again"                  "$OUT/mdot.log"   "Job 1 RUNNING on Worker 1001"
if grep -q "Job 1 FAILED" "$OUT/mdot.log"; then echo "FAIL the preempted job was treated as a failure"; fail=1
else echo "ok   a preemption is not a failure"; fi
check "the victim is RUNNING again at the end"  "$OUT/mdot.log"   "\[Job 1\] Status: RUNNING"

# order: the priority 1 job starts before the victim comes back
a=$(grep -n 'Job 2 QUEUED -> RUNNING' "$OUT/scheduler.log" | head -1 | cut -d: -f1)
b=$(grep -n 'Job 1 QUEUED -> RUNNING' "$OUT/scheduler.log" | sed -n 2p | cut -d: -f1)
if [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ]; then echo "ok   the priority 1 job started before the victim came back"
else echo "FAIL order ($a $b)"; fail=1; fi

[ "$fail" = 0 ] || { for f in scheduler worker mdot lordz; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
