#!/usr/bin/env bash
# Recurring jobs, end to end (one worker). lordz registers `ls` every 2 s:
#   the first copy comes at once, then one about every 2 s, each with an event
#   `crons` lists it with its run count; mdot cannot cancel it, lordz can
#   after cancel-cron no more copies appear
# Also: -every with -depends-on is refused, template ids are separate from job ids.
#
#   make && bash tests/scripts/cron.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19300}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; }
trap 'stop_all; rm -rf "$OUT"' EXIT

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 4 -ram 1024 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 & PIDS+=($!)
sleep 1

J="-cores 1 -ram 100 -time 20 -prio 2"
( sleep 0.3; echo "submit ls $J -every 2"              # template 1: a copy at once, then every 2 s
  sleep 6.5; echo "crons"
  echo "submit ls $J -every 5 -depends-on 1"           # refused
  echo "cancel-cron 1"                                  # (the first attempt is mdot's, below)
  sleep 1;   echo "cancel-cron 1"                       # already cancelled
  echo "cancel-cron 77"                                 # unknown
  echo "submit ls $J -every 100"                        # template 2 (not 3, not 7...)
  echo "submit ls $J"                                   # an ordinary job: the next job id
  echo "crons"
  sleep 4;   echo "exit" ) | ./client -user lordz -discovery-port "$DPORT" >"$OUT/lordz.log" 2>&1 & PIDS+=($!)

( sleep 3; echo "cancel-cron 1"; sleep 9; echo "exit" ) | ./client -user mdot -discovery-port "$DPORT" >"$OUT/mdot.log" 2>&1 & PIDS+=($!)

sleep 14

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q -e "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
check "registering answers with a template id"   "$OUT/lordz.log" "Cron ID assigned: 1"
check "the first copy comes at once"             "$OUT/lordz.log" "Cron 1 injected Job 1 (run #1)."
check "then more copies"                         "$OUT/lordz.log" "Cron 1 injected Job 3 (run #3)."
check "crons lists the template"                 "$OUT/lordz.log" "1 .*2s .*[3-9] .*lordz .*ls"
check "-every with -depends-on is refused"       "$OUT/lordz.log" "recurring job cannot have dependencies"
check "someone else cannot cancel it"            "$OUT/mdot.log"  "belongs to someone else"
check "the owner can cancel it"                  "$OUT/lordz.log" "Recurring job cancelled"
check "cancelling again is refused"              "$OUT/lordz.log" "already cancelled"
check "an unknown template is refused"           "$OUT/lordz.log" "No such recurring job"
check "a second template gets id 2"              "$OUT/lordz.log" "Cron ID assigned: 2"

n=$(grep -c "Cron 1 injected" "$OUT/lordz.log")
last=$(grep "Cron 1 injected" "$OUT/lordz.log" | tail -1 | grep -o 'run #[0-9]*')
total=$(grep -c "Cron 1 injected" "$OUT/scheduler.log")
if [ "$n" = "$total" ] && [ "$n" -ge 3 ] && [ "$n" -le 6 ]; then echo "ok   copies stopped after cancel-cron ($n in all, last $last)"
else echo "FAIL copies: client saw $n, scheduler injected $total"; fail=1; fi
# the cancelled template's copies that were already queued still ran to completion
check "copies already queued were left alone"    "$OUT/lordz.log" "Job 1 COMPLETED successfully"
check "an ordinary job is numbered after the copies" "$OUT/lordz.log" "Job ID assigned: $((n + 2))"

[ "$fail" = 0 ] || { for f in scheduler lordz mdot; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
