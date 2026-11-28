#!/usr/bin/env bash
# Heartbeats and fault tolerance, end to end:
#   A. a worker freezes (SIGSTOP, like a closed laptop lid) while it runs a job:
#      SUSPECTED, then DEAD, the job moves back to QUEUED and runs on the other
#      worker as attempt 2; the frozen worker wakes up, kills its stale job and
#      registers again
#   B. the scheduler freezes: the worker notices the silence, kills its job and
#      registers again once the scheduler is back
#   C. a worker is killed on every attempt: after 3 attempts the job is FAILED_PERMANENT
#
#   make && make tests && bash tests/scripts/heartbeat.sh
set -u
cd "$(dirname "$0")/../.."

BASE=${BASE:-18500}
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin

# Every process we start is remembered, so nothing outlives the script.
PIDS=()
stop_all() {
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && { kill -CONT "$p" 2>/dev/null; kill "$p" 2>/dev/null; }; done
    pkill -x spin 2>/dev/null
    PIDS=()
}
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/spin "$BIN/" && chmod 755 "$BIN/spin"

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
wait_for() {   # wait_for <file> <pattern> <seconds>
    for _ in $(seq $(( $3 * 5 ))); do grep -q -e "$2" "$1" && return 0; sleep 0.2; done
    return 1
}

# Scenario N uses its own ports: scheduler BASE+N, discovery BASE+100+N.
# Each of these leaves the new process id in $LAST.
scheduler() { ./scheduler "$((BASE+$1))" FIFO -discovery-port "$((BASE+100+$1))" >>"$OUT/sched$1.log" 2>&1 &
              LAST=$!; PIDS+=("$LAST"); }
worker()    { env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 2 -ram 512 -discovery-port "$((BASE+100+$1))" >>"$OUT/worker$1$2.log" 2>&1 &
              LAST=$!; PIDS+=("$LAST"); }
client()    { ( sleep 1; echo "submit $BIN/spin -cores 1 -ram 100 -time 120 -prio 2"; sleep "$2" ) \
                  | ./client -user hb -discovery-port "$((BASE+100+$1))" >"$OUT/client$1.log" 2>&1 &
              LAST=$!; PIDS+=("$LAST"); }

echo "== A: a frozen worker"
scheduler 1; sleep 0.4
worker 1 a; W1=$LAST; sleep 0.6
client 1 30
wait_for "$OUT/client1.log" "Job 1 RUNNING on Worker 1001" 5
worker 1 b; sleep 0.6
kill -STOP "$W1"
wait_for "$OUT/client1.log" "SUSPECTED" 6
check "a frozen worker is SUSPECTED"      "$OUT/client1.log" "WARNING: Worker 1001 SUSPECTED (missed heartbeat)."
wait_for "$OUT/client1.log" "attempt 2) RUNNING" 12
check "then declared DEAD"                "$OUT/client1.log" "WARNING: Worker 1001 DEAD."
check "its job moves back to QUEUED"      "$OUT/client1.log" "Job 1 (attempt 1) moved back to QUEUED."
check "and runs on the other worker"      "$OUT/client1.log" "Job 1 (attempt 2) RUNNING on Worker 1002."
kill -CONT "$W1"
wait_for "$OUT/worker1a.log" "Killed 1 running job" 12
check "the woken worker killed its stale job" "$OUT/worker1a.log" "Killed 1 running job"
wait_for "$OUT/sched1.log" "Worker 1003 connected" 20
check "and registered again as a new worker"  "$OUT/sched1.log" "Worker 1003 connected"
stop_all

echo "== B: a frozen scheduler"
scheduler 2; S=$LAST; sleep 0.4
worker 2 a; sleep 0.6
client 2 40
wait_for "$OUT/client2.log" "Job 1 RUNNING on Worker 1001" 5
kill -STOP "$S"
wait_for "$OUT/worker2a.log" "No word from the scheduler" 12
check "the worker noticed the silence"        "$OUT/worker2a.log" "No word from the scheduler for 6 s"
check "and killed its job"                    "$OUT/worker2a.log" "Killed 1 running job"
if pgrep -x spin >/dev/null; then echo "FAIL the job process is still alive"; fail=1
else echo "ok   no job process left behind"; fi
kill -CONT "$S"
wait_for "$OUT/sched2.log" "Worker 1002 connected" 25
check "the worker registered again once the scheduler was back" "$OUT/sched2.log" "Worker 1002 connected"
stop_all

echo "== C: the worker dies on every attempt"
scheduler 3; sleep 0.4
client 3 40
for n in 1 2 3; do
    worker 3 "$n"; W=$LAST
    if [ "$n" = 1 ]; then pat="Job 1 RUNNING on Worker 100$n"; else pat="Job 1 (attempt $n) RUNNING on Worker 100$n"; fi
    wait_for "$OUT/client3.log" "$pat" 10
    check "attempt $n started" "$OUT/client3.log" "$pat"
    kill -9 "$W"; wait "$W" 2>/dev/null
    pkill -x spin 2>/dev/null          # SIGKILL gave the worker no chance to clean up
done
wait_for "$OUT/client3.log" "FAILED_PERMANENT" 8
check "after 3 attempts: FAILED_PERMANENT" "$OUT/client3.log" "Job 1 FAILED_PERMANENT after 3 attempts"

[ "$fail" = 0 ] || { for f in "$OUT"/*.log; do echo "--- $(basename "$f")"; cat "$f"; done; }
exit "$fail"
