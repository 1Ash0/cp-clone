#!/usr/bin/env bash
# What happens when the scheduler goes away and comes back:
#   - the worker kills its running job (no process, no directory left behind),
#     finds the scheduler again by discovery and registers as a new worker
#   - a client that was sitting at its prompt logs in again by itself
#
#   make && make tests && bash tests/scripts/reconnect.sh
set -u
cd "$(dirname "$0")/../.."

TCP=${TCP:-18400}
UDP=${UDP:-19400}
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
CLIENT=0
trap 'kill $(jobs -p) $CLIENT 2>/dev/null; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/spin "$BIN/" && chmod 755 "$BIN/spin"

start_scheduler() { ./scheduler "$TCP" FIFO -discovery-port "$UDP" >>"$OUT/scheduler.log" 2>&1 & SCHED=$!; }

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
wait_for() {   # wait_for <file> <pattern> <seconds>
    for _ in $(seq $(( $3 * 5 ))); do grep -q "$2" "$1" && return 0; sleep 0.2; done
    return 1
}

start_scheduler
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 2 -ram 512 -discovery-port "$UDP" >"$OUT/worker.log" 2>&1 &
( sleep 1
  echo "submit $BIN/spin -cores 1 -ram 100 -time 60 -prio 2"   # runs until the scheduler vanishes
  sleep 25
  echo "exit" ) | ./client -user rc -discovery-port "$UDP" >"$OUT/client.log" 2>&1 &
CLIENT=$!
wait_for "$OUT/client.log" "Job 1 RUNNING" 5
check "job is running before the scheduler stops" "$OUT/client.log" "Job 1 RUNNING"

kill "$SCHED"; wait "$SCHED" 2>/dev/null
sleep 1
check "worker noticed and killed its job"  "$OUT/worker.log" "Lost the scheduler. Killed 1 running job"
if pgrep -x spin >/dev/null; then echo "FAIL the job process is still alive"; fail=1
else echo "ok   no job process left behind"; fi
if ls -d /tmp/osn_job_* >/dev/null 2>&1; then echo "FAIL job directory left behind"; fail=1
else echo "ok   job directory removed"; fi

start_scheduler                       # same ports, brand new scheduler
wait_for "$OUT/scheduler.log" "Worker 1001 connected" 25
check "worker registered again as a new worker" "$OUT/scheduler.log" "Worker 1001 connected"
wait_for "$OUT/client.log" "Reconnected as rc" 20
check "client reconnected and logged in again"  "$OUT/client.log" "Reconnected as rc"
check "scheduler saw the client again"          "$OUT/scheduler.log" "Client 'rc' connected"
n=$(grep -c "Registered successfully" "$OUT/worker.log")
if [ "$n" -ge 2 ]; then echo "ok   worker registered $n times in one run"; else echo "FAIL registered only $n time(s)"; fail=1; fi

[ "$fail" = 0 ] || { for f in scheduler worker client; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
