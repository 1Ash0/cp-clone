#!/usr/bin/env bash
# Streaming logs, end to end:
#   A follows a job that prints a line every 0.4 s: the lines arrive while the job
#     runs, then the footer "-- Job 1 finished --" and the prompt comes back
#   B follows a long job and presses Ctrl+C: the client does not quit, the prompt
#     returns, no more lines arrive, and `logs` still shows what the job printed
#
#   make && make tests && bash tests/scripts/streaming.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19000}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x chatter 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/chatter tests/bin/chatterlong "$BIN/" && chmod 755 "$BIN"/chatter*

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 2 -ram 512 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 & PIDS+=($!)
sleep 1

# Timeline from here (seconds): A submits at 1, follows at 2; B submits at 1.5, follows at 3.
( sleep 1; echo "submit $BIN/chatter -cores 1 -ram 100 -time 30 -prio 2"
  sleep 1; echo "logs 1 -f"
  sleep 8; echo "status 1"
  sleep 0.7; echo "exit" ) | ./client -user fa -discovery-port "$DPORT" >"$OUT/a.log" 2>&1 & PIDS+=($!)

( sleep 1.5; echo "submit $BIN/chatterlong -cores 1 -ram 100 -time 100 -prio 2"
  sleep 1.5; echo "logs 2 -f"
  sleep 5.5; echo "status 2"
  sleep 0.7; echo "logs 2"
  sleep 1;   echo "exit" ) | ./client -user fb -discovery-port "$DPORT" >"$OUT/b.log" 2>&1 &
BCLIENT=$!; PIDS+=($BCLIENT)

fail=0
ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; fail=1; }
ticks() { grep -c '^tick\|client> tick' "$1"; }    # the first line of output follows the prompt

sleep 3.5                                           # A has been following for ~1.5 s
if grep -q 'tick 1' "$OUT/a.log" && ! grep -q 'tick 10' "$OUT/a.log"; then
    ok "lines arrive while the job is still running"
else bad "A did not see partial output in time"; fi

sleep 2.5                                           # t = 6: B presses Ctrl+C
kill -INT "$BCLIENT"
sleep 0.8
if kill -0 "$BCLIENT" 2>/dev/null; then ok "Ctrl+C did not quit the client"; else bad "the client quit on Ctrl+C"; fi
n1=$(ticks "$OUT/b.log")
sleep 1.2
n2=$(ticks "$OUT/b.log")
if [ "$n1" = "$n2" ] && [ "$n1" -gt 0 ]; then ok "after Ctrl+C no more lines arrive ($n1 seen)"; else bad "lines kept arriving after Ctrl+C ($n1 then $n2)"; fi

sleep 4                                             # let everything finish
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then ok "$1"; else bad "$1"; fi
}
check "A saw the last line"                  "$OUT/a.log" "tick 10"
check "A got the footer"                     "$OUT/a.log" "-- Job 1 finished --"
check "the prompt came back and status works" "$OUT/a.log" "\[Job 1\] Status: COMPLETED"
check "B's prompt came back after Ctrl+C"     "$OUT/b.log" "client> $"
check "B's job kept running after the follow" "$OUT/b.log" "\[Job 2\] Status: RUNNING"
check "plain logs still shows what it printed" "$OUT/b.log" "tick 1"
check "the scheduler logged the follow"       "$OUT/scheduler.log" "Client 'fa' following Job 1 logs"
check "and the stop"                          "$OUT/scheduler.log" "Client 'fb' stopped following Job 2 logs"

[ "$fail" = 0 ] || { for f in scheduler a b; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
