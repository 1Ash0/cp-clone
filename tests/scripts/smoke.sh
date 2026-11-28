#!/usr/bin/env bash
# Smoke test: one scheduler, one worker, one client. Runs a job that
# succeeds, one that exits non-zero, and one that does not exist.
# Needs ./scheduler ./worker ./client (run `make` first).
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-18090}
DPORT=$((PORT + 1000))        # own discovery port: never answer (or hear) another scheduler
OUT=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$OUT"' EXIT

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 &
sleep 0.3
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker 127.0.0.1 "$PORT" -cores 2 -ram 512 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 &
sleep 0.3

# The scheduling pass runs once a second, so give the jobs a few seconds.
( echo "nodes"
  echo "submit ls -cores 1 -ram 100 -time 5 -prio 1"
  echo "submit false -cores 1 -ram 100 -time 5 -prio 2"
  echo "submit no_such_cmd_xyz -cores 1 -ram 100 -time 5 -prio 2"
  echo "submit ls -cores 0 -ram 100 -time 5 -prio 2"
  echo "submit ls -cores 1 -ram 100 -time 5"      # no -prio
  sleep 4
  echo "status 1"
  echo "status 2"
  echo "status 99"
  echo "logs 1"           # ls lists the job directory: its own output.log
  echo "logs 99"
  sleep 0.5
  echo "exit" ) | ./client 127.0.0.1 "$PORT" -user smoke -discovery-port "$DPORT" >"$OUT/client.log" 2>&1

fail=0
check() {   # check <description> <pattern>
    if grep -q -e "$2" "$OUT/client.log"; then echo "ok   $1"
    else echo "FAIL $1"; fail=1; fi
}
check "nodes lists the worker"  "1001 .*ALIVE"
check "job 1 is running"        "Job 1 RUNNING on Worker 1001"
check "job 1 completed"         "Job 1 COMPLETED successfully"
check "job 2 failed (code 1)"   "Job 2 FAILED. Reason: Exited with code 1"
check "job 3 failed (code 127)" "Job 3 FAILED. Reason: Exited with code 127"
check "bad submit is refused"   "Submit failed\|are required"
check "missing -prio is refused"  "-prio is required"
check "nodes has the cluster header" "--- Cluster Status ---"
check "status shows state"      "\[Job 1\] Status: COMPLETED"
check "status shows the owner"  "\[Job 1\] User: smoke"
check "status shows the worker" "\[Job 1\] Assigned to: Worker 1001"
check "status shows peak RAM"    "- Peak RAM: [0-9]*MB / 100MB Limit"
check "status shows CPU time"    "- CPU Time: [0-9.]*s"
check "status shows the reason" "\[Job 2\] Reason: Exited with code 1"
check "status of unknown job"   "\[Job 99\] NO_SUCH_JOB"
check "logs shows the job's output" "output.log"
check "logs of an unknown job"      "No such job (99)"

[ "$fail" = 0 ] || { echo "--- client.log"; cat "$OUT/client.log"; }
exit "$fail"
