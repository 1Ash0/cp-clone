#!/usr/bin/env bash
# Cancel, end to end, on a one-core worker:
#   job 1 runs, job 2 waits behind it
#   cancel 2 (QUEUED)  -> CANCELLED, never runs
#   cancel 1 (RUNNING) -> the worker kills it, the core is free again
#   job 3 then starts on that core
# plus the refusals: unknown job, already cancelled, and someone else's job.
#
#   make && make tests && bash tests/scripts/cancel.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-18800}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x spin 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/spin "$BIN/" && chmod 755 "$BIN/spin"

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 512 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 & PIDS+=($!)
sleep 1

SUBMIT="submit $BIN/spin -cores 1 -ram 100 -time 120 -prio 2"
( echo "$SUBMIT"            # job 1: takes the only core
  sleep 1; echo "$SUBMIT"   # job 2: has to wait
  sleep 1; echo "cancel 2"
  sleep 1; echo "cancel 1"
  sleep 1.5; echo "$SUBMIT" # job 3: gets the freed core
  sleep 1.5
  echo "cancel 99"
  echo "cancel 1"
  echo "status 1"
  sleep 1
  echo "exit" ) | ./client -user lordz -discovery-port "$DPORT" >"$OUT/client.log" 2>&1 & PIDS+=($!)

# a second user tries to cancel lordz's job 3
( sleep 9.5; echo "cancel 3"; sleep 1 ) | ./client -user mdot -discovery-port "$DPORT" >"$OUT/other.log" 2>&1 & PIDS+=($!)
sleep 13

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
check "job 1 started"                      "$OUT/client.log" "Job 1 RUNNING on Worker 1001"
check "job 2 was queued, then cancelled"   "$OUT/client.log" "Job 2 QUEUED -> CANCELLED (requested by lordz)."
check "job 1 was running, then cancelled"  "$OUT/client.log" "Job 1 RUNNING -> CANCELLED (requested by lordz)."
check "the worker killed it on request"    "$OUT/worker.log" "Job 1: killing it, as the scheduler asked"
check "and reported it as cancelled"       "$OUT/worker.log" "Job 1 finished: Cancelled by request"
check "the freed core runs job 3"          "$OUT/client.log" "Job 3 RUNNING on Worker 1001"
if grep -q "Job 2 RUNNING" "$OUT/client.log"; then echo "FAIL the cancelled queued job ran anyway"; fail=1
else echo "ok   the cancelled queued job never ran"; fi
check "unknown job is refused"             "$OUT/client.log" "No such job"
check "cancelling twice is refused"        "$OUT/client.log" "already cancelled"
check "status shows CANCELLED"             "$OUT/client.log" "\[Job 1\] Status: CANCELLED"
check "someone else's job is refused"      "$OUT/other.log"  "belongs to someone else"
if ls -d /tmp/osn_job_1 >/dev/null 2>&1; then echo "FAIL job 1's directory is still there"; fail=1
else echo "ok   job 1's directory was cleaned up"; fi

[ "$fail" = 0 ] || { for f in scheduler worker client other; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
