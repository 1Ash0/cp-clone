#!/usr/bin/env bash
# Migration, end to end:
#   a counting job runs on worker 1, the owner types `migrate 1`;
#   the worker stops it politely (SIGTERM: the job saves a last checkpoint and exits),
#   the job goes back to QUEUED and starts on worker 2, which receives the checkpoint
#   first, so the count carries on instead of restarting.
# plus a job that ignores SIGTERM (killed after 2 s), and the refusals: unknown job, someone else's job, a job that is not running.
#
#   make && make tests && bash tests/scripts/migrate.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19100}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x counter 2>/dev/null; pkill -9 -x stubborn 2>/dev/null; }
trap 'stop_all; sleep 0.3; rm -rf "$OUT" /tmp/osn_job_1 /tmp/osn_job_2' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/counter tests/bin/stubborn "$BIN/" && chmod 755 "$BIN/counter" "$BIN/stubborn"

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
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 512 -discovery-port "$DPORT" >"$OUT/worker1.log" 2>&1 & PIDS+=($!)
sleep 0.6

mkfifo "$OUT/cmd"
./client -user mg -discovery-port "$DPORT" <"$OUT/cmd" >"$OUT/client.log" 2>&1 & PIDS+=($!)
exec 3>"$OUT/cmd"
echo "migrate 5" >&3                                  # no such job
echo "submit $BIN/counter -cores 1 -ram 100 -time 120 -prio 2" >&3
wait_for "$OUT/client.log" "Job 1 RUNNING on Worker 1001" 5
check "job 1 started on the first worker" "$OUT/client.log" "Job 1 RUNNING on Worker 1001"
check "migrating an unknown job is refused" "$OUT/client.log" "No such job"

env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 512 -discovery-port "$DPORT" >"$OUT/worker2.log" 2>&1 & PIDS+=($!)
sleep 4                                               # it counts and saves checkpoints meanwhile

# someone else may not move it
( echo "migrate 1"; sleep 1 ) | ./client -user other -discovery-port "$DPORT" >"$OUT/other.log" 2>&1
check "someone else's job is refused" "$OUT/other.log" "belongs to someone else"

echo "migrate 1" >&3
wait_for "$OUT/client.log" "Job 1 (attempt 2) RUNNING on Worker 1002" 12
check "the owner is told where it resumes from" "$OUT/client.log" "Migrating Job 1 off Worker 1001. It will resume from checkpoint #[0-9]*."
check "the worker sent SIGTERM first"           "$OUT/worker1.log" "Job 1: moving to another worker: SIGTERM now"
check "the job saved and stopped by itself (no SIGKILL needed)" "$OUT/worker1.log" "Job 1 finished: Moved to another worker"
if grep -q "still running 2 s after SIGTERM" "$OUT/worker1.log"; then echo "FAIL the job needed SIGKILL"; fail=1
else echo "ok   no SIGKILL was needed"; fi
check "it went back to QUEUED, resuming from a checkpoint" "$OUT/client.log" "Job 1 stopped on Worker 1001 and moved back to QUEUED; it resumes from checkpoint #[0-9]*."
check "and runs on the other worker"            "$OUT/client.log" "Job 1 (attempt 2) RUNNING on Worker 1002"
check "the new worker got the checkpoint first" "$OUT/worker2.log" "Job 1: received its checkpoint #[0-9]*"

sleep 2
echo "logs 1" >&3
sleep 1
resumed=$(grep -o 'resumed from [0-9]*' "$OUT/client.log" | tail -1 | grep -o '[0-9]*$')
if [ -n "${resumed:-}" ] && [ "$resumed" -gt 0 ]; then echo "ok   the count continued from $resumed on the new worker"
else echo "FAIL the job did not resume (saw: '${resumed:-nothing}')"; fail=1; fi

# a job that is not running cannot be migrated: cancel it, then try
echo "cancel 1" >&3
sleep 1
echo "migrate 1" >&3
sleep 1
check "migrating a job that is not running is refused" "$OUT/client.log" "Only a RUNNING job can be migrated"

# a job that ignores SIGTERM is killed after 2 s, and still moves
echo "submit $BIN/stubborn -cores 1 -ram 100 -time 120 -prio 2" >&3
wait_for "$OUT/client.log" "Job 2 RUNNING" 8
# RUNNING is announced when the job is assigned: wait until the process really runs and has
# had a moment to set up its SIGTERM handling, or the signal would kill it politely
for _ in $(seq 25); do cat "$OUT/worker1.log" "$OUT/worker2.log" | grep -q "Job 2 started" && break; sleep 0.2; done
sleep 1
echo "migrate 2" >&3
wait_for "$OUT/client.log" "Job 2 stopped on Worker" 10
if cat "$OUT/worker1.log" "$OUT/worker2.log" | grep -q "Job 2: still running 2 s after SIGTERM, killing it"; then echo "ok   a job that ignores SIGTERM is killed after 2 s"
else echo "FAIL the stubborn job was not killed after 2 s"; fail=1; fi
check "and it moved back to QUEUED anyway" "$OUT/client.log" "Job 2 stopped on Worker [0-9]* and moved back to QUEUED"

echo "exit" >&3
[ "$fail" = 0 ] || { for f in scheduler worker1 worker2 client other; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
