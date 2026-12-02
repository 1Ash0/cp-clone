#!/usr/bin/env bash
# Graceful draining, end to end:
#   worker 1001 runs a job; the admin types `drain` on its stdin
#     -> the scheduler marks it DRAINING and gives it no new jobs (job 2 goes to 1002)
#     -> its running job still finishes normally (COMPLETED, not rescued)
#     -> then it says goodbye and exits with status 0, and nobody is warned
#   a second worker is drained with Ctrl+C (SIGINT): same thing, with no jobs to wait for
#
#   make && make tests && bash tests/scripts/drain.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19100}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x chatter 2>/dev/null; }
trap 'exec 3>&- 2>/dev/null; stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/chatter "$BIN/" && chmod 755 "$BIN/chatter"

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4

# Worker 1001 gets its stdin from a fifo that we keep open, so we can type `drain` into it.
# (Workers started without this have stdin at /dev/null: end of input is NOT a drain request.)
mkfifo "$OUT/admin.in"
exec 3<>"$OUT/admin.in"
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 2 -ram 512 -discovery-port "$DPORT" <&3 >"$OUT/w1.log" 2>&1 &
W1=$!; PIDS+=($W1)
sleep 0.7
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 2 -ram 512 -discovery-port "$DPORT" >"$OUT/w2.log" 2>&1 & W2=$!; PIDS+=($W2)
sleep 0.7

( sleep 0.5; echo "submit $BIN/chatter -cores 1 -ram 100 -time 30 -prio 2"   # job 1: ~4 s, lands on 1001
  sleep 2.5; echo "submit $BIN/chatter -cores 1 -ram 100 -time 30 -prio 2"   # job 2: after the drain began
  sleep 6;   echo "nodes"
  sleep 0.5; echo "exit" ) | ./client -user dr -discovery-port "$DPORT" >"$OUT/client.log" 2>&1 & PIDS+=($!)

sleep 2
echo "drain" >&3                                    # t = 2: job 1 is running on 1001

fail=0
ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; fail=1; }
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then ok "$1"; else bad "$1"; fi
}

sleep 8
wait "$W1" 2>/dev/null; rc1=$?
if [ "$rc1" = 0 ]; then ok "the drained worker exited with status 0"; else bad "worker 1001 exited with status $rc1"; fi
check "it announced the drain"                  "$OUT/w1.log" "Draining initiated locally."
check "and waited for its job"                  "$OUT/w1.log" "Waiting for 1 running job(s) to finish"
check "the scheduler marked it DRAINING"        "$OUT/scheduler.log" "Worker 1001 -> DRAINING"
check "and acknowledged it"                     "$OUT/w1.log" "The scheduler knows: no new jobs will come."
check "its job finished normally"               "$OUT/client.log" "Job 1 COMPLETED successfully"
check "the new job went to the other worker"    "$OUT/client.log" "Job 2 RUNNING on Worker 1002"
check "the drain completed after the job"       "$OUT/w1.log" "Drain complete (0 active jobs). Exiting gracefully."
check "the scheduler saw a clean departure"     "$OUT/scheduler.log" "Worker 1001 finished draining and left"
if grep -q -e 'WARNING\|moved back to QUEUED\|missed heartbeats\|connection lost' "$OUT/client.log" "$OUT/scheduler.log"; then
    bad "a drained worker leaving was treated as a failure"
else ok "no warnings, nothing rescued"; fi
check "nodes no longer lists it, 1002 remains"   "$OUT/client.log" "1002 .*ALIVE"
if grep -q "1001 .*\(ALIVE\|DRAINING\)" "$OUT/client.log"; then bad "nodes still lists 1001"; else ok "nodes does not list 1001"; fi
kill -0 "$W2" 2>/dev/null && ok "the other worker (stdin at end of input) is still running" || bad "worker 1002 died"

# Ctrl+C: a third worker, idle, drained with SIGINT
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 2 -ram 512 -discovery-port "$DPORT" >"$OUT/w3.log" 2>&1 & W3=$!; PIDS+=($W3)
sleep 1.5
kill -INT "$W3"
wait "$W3" 2>/dev/null; rc3=$?
if [ "$rc3" = 0 ]; then ok "Ctrl+C: the worker exited with status 0"; else bad "Ctrl+C: exit status $rc3"; fi
check "Ctrl+C drained it like the command does"  "$OUT/w3.log" "Draining initiated locally."
check "and it left cleanly"                      "$OUT/w3.log" "Drain complete (0 active jobs)"

[ "$fail" = 0 ] || { for f in scheduler w1 w2 w3 client; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
