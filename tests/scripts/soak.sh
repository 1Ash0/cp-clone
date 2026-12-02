#!/usr/bin/env bash
# Stability: a scheduler, two workers and a client left alone for a while (default 240 s) with
# long-running jobs on both workers. Healthy workers must never be warned about: no SUSPECTED,
# no DEAD, no job requeued. (A heartbeat timer that drifts by half a second shows up here.)
#
#   make && make tests && bash tests/scripts/soak.sh [seconds]
set -u
set +m
cd "$(dirname "$0")/../.."
SECS=${1:-240}
PORT=${PORT:-19700}
OUT=$(mktemp -d)
trap 'kill -9 $(jobs -p) 2>/dev/null; pkill -9 -x nap 2>/dev/null; rm -rf "$OUT" /tmp/osn_job_* 2>/dev/null' EXIT

./scheduler $PORT FIFO -discovery-port $((PORT + 1000)) >"$OUT/sched.log" 2>&1 &
sleep 0.4
for n in 1 2; do
    OSN_CACHE_DIR="$OUT/cache$n" ./worker 127.0.0.1 $PORT -cores 4 -ram 1024 -discovery-port $((PORT + 1000)) </dev/null >"$OUT/w$n.log" 2>&1 &
done
sleep 1
mkfifo "$OUT/in"; exec 7<>"$OUT/in"
./client 127.0.0.1 $PORT -user soak -discovery-port $((PORT + 1000)) <&7 >"$OUT/client.log" 2>&1 &
sleep 0.5
echo "submit ./sample_test/nap -cores 1 -ram 50 -time $((SECS + 60)) -prio 2" >&7
echo "submit ./sample_test/nap -cores 1 -ram 50 -time $((SECS + 60)) -prio 2" >&7
sleep "$SECS"

fail=0
susp=$(grep -c 'SUSPECTED' "$OUT/sched.log"); dead=$(grep -c -- '-> DEAD' "$OUT/sched.log")
req=$(grep -c 'moved back to QUEUED' "$OUT/client.log"); warn=$(grep -c 'WARNING' "$OUT/client.log")
echo "ran $SECS s: SUSPECTED=$susp DEAD=$dead requeued=$req client warnings=$warn"
[ "$susp" = 0 ] && [ "$dead" = 0 ] && [ "$req" = 0 ] && [ "$warn" = 0 ] && echo "ok   no false alarms" || { echo "FAIL false alarms"; fail=1; }
exit $fail
