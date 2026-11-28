#!/usr/bin/env bash
# Checkpoints, end to end:
#   a counting job saves its number as it goes; its worker is killed (kill -9, no goodbye);
#   the scheduler retries the job on the other worker, which first receives the saved
#   checkpoint, so the job carries on from its last number instead of starting at 1.
#
#   make && make tests && bash tests/scripts/checkpoint.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-18900}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x counter 2>/dev/null; }
trap 'stop_all; sleep 0.3; rm -rf "$OUT" /tmp/osn_job_1' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/counter "$BIN/" && chmod 755 "$BIN/counter"

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
wait_for() {   # wait_for <file> <pattern> <seconds>
    for _ in $(seq $(( $3 * 5 ))); do grep -q -e "$2" "$1" && return 0; sleep 0.2; done
    return 1
}

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 512 -discovery-port "$DPORT" >"$OUT/worker1.log" 2>&1 & W1=$!; PIDS+=($W1)
sleep 0.6

# the client stays connected and takes its commands from a pipe we write to
mkfifo "$OUT/cmd"
./client -user ck -discovery-port "$DPORT" <"$OUT/cmd" >"$OUT/client.log" 2>&1 & PIDS+=($!)
exec 3>"$OUT/cmd"
echo "submit $BIN/counter -cores 1 -ram 100 -time 120 -prio 2" >&3
wait_for "$OUT/client.log" "Job 1 RUNNING on Worker 1001" 5
check "job 1 started on the first worker" "$OUT/client.log" "Job 1 RUNNING on Worker 1001"

# the second worker joins, then the job runs long enough to save a few checkpoints
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 512 -discovery-port "$DPORT" >"$OUT/worker2.log" 2>&1 & PIDS+=($!)
sleep 4
echo "status 1" >&3
wait_for "$OUT/client.log" "Checkpoint: #" 3
check "the scheduler has a checkpoint for it (status shows it)" "$OUT/client.log" "Checkpoint: #[0-9]*, [0-9]* bytes"
check "the worker sent checkpoints" "$OUT/worker1.log" "checkpoint #1 (.* bytes) sent"

kill -9 "$W1"; wait "$W1" 2>/dev/null
pkill -x counter 2>/dev/null                       # SIGKILL gave the worker no chance to clean up
wait_for "$OUT/client.log" "attempt 2) RUNNING" 15
check "the job runs again on the other worker" "$OUT/client.log" "Job 1 (attempt 2) RUNNING on Worker 1002"
check "the scheduler sent the saved checkpoint" "$OUT/scheduler.log" "Job 1: sending checkpoint #[0-9]*"
check "the new worker received it before starting" "$OUT/worker2.log" "Job 1: received its checkpoint #[0-9]*"

sleep 2
echo "logs 1" >&3
sleep 1
resumed=$(grep -o 'resumed from [0-9]*' "$OUT/client.log" | tail -1 | grep -o '[0-9]*$')
if [ -n "${resumed:-}" ] && [ "$resumed" -gt 0 ]; then echo "ok   the job resumed from $resumed, not from the beginning"
else echo "FAIL the job did not resume (saw: '${resumed:-nothing}')"; fail=1; fi

echo "exit" >&3
[ "$fail" = 0 ] || { for f in scheduler worker1 worker2 client; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
