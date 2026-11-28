#!/usr/bin/env bash
# Dependencies and groups, end to end (one worker, 4 cores). Job ids in submit order:
#   1 chatter (about 4 s)           5 chatter -group 7
#   2 ls, depends on 1              6 ls, depends on group 7 (jobs 4 and 5)
#   3 ls, depends on 1,2            7 false, depends on 1 (it fails once it runs)
#   4 chatter -group 7              8 ls, depends on 7      9 ls, depends on 8
# Refused: unknown job, unknown group, more than 32 dependencies.
# After job 7 has failed: a job that depends on 7 is cancelled at once.
#
#   make && make tests && bash tests/scripts/deps.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19200}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x chatter 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/chatter "$BIN/" && chmod 755 "$BIN/chatter"

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 4 -ram 1024 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 & PIDS+=($!)
sleep 1

J="-cores 1 -ram 100 -time 20 -prio 2"
MANY=$(seq -s, 1 33)
( sleep 0.3
  echo "submit $BIN/chatter $J"                        # 1
  echo "submit ls $J -depends-on 1"                    # 2
  echo "submit ls $J -depends-on 1,2"                  # 3
  echo "submit ls $J -depends-on 99"                   # refused: no such job
  echo "submit ls $J -depends-on g55"                  # refused: no such group
  echo "submit ls $J -depends-on $MANY"                # refused by the client: too many
  echo "submit $BIN/chatter $J -group 7"               # 4
  echo "submit $BIN/chatter $J -group 7"               # 5
  echo "submit ls $J -depends-on g7"                   # 6
  echo "submit false $J -depends-on 1"                 # 7
  echo "submit ls $J -depends-on 7"                    # 8
  echo "submit ls $J -depends-on 8"                    # 9
  sleep 1;  echo "status 6"
  sleep 6;  echo "submit ls $J -depends-on 7"          # 10: job 7 has failed by now
  sleep 1;  echo "status 9"
  sleep 0.5; echo "exit" ) | ./client -user dp -discovery-port "$DPORT" >"$OUT/client.log" 2>&1 & PIDS+=($!)
sleep 11

fail=0
check() {   # check <description> <pattern>
    if grep -q -e "$2" "$OUT/client.log"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}
check "job 2 waits on job 1"                 "Job submitted (WAITING on Job 1)."
check "job 3 waits on jobs 1 and 2"          "Job submitted (WAITING on Jobs 1, 2)."
check "unknown job is refused"               "Job 99 does not exist."
check "unknown group is refused"             "Group 55 does not exist."
check "too many dependencies: client refuses" "TOO_MANY_DEPS"
check "a group dependency waits for its members" "Job submitted (WAITING on Jobs 4, 5)."
check "status of a waiting job"              "\[Job 6\] Waiting on:"
check "job 1 completes"                      "Job 1 COMPLETED successfully."
check "job 2 wakes up"                       "Job 2 moved from WAITING to QUEUED (dependency satisfied)."
check "job 3 wakes up after job 2"           "Job 3 moved from WAITING to QUEUED (dependency satisfied)."
check "job 6 wakes up after the whole group" "Job 6 moved from WAITING to QUEUED (dependency satisfied)."
check "job 7 runs and fails"                 "Job 7 FAILED."
check "its dependent is cancelled"           "Job 8 WAITING -> CANCELLED (dependency Job 7 FAILED)."
check "and that one's dependent too (cascade)" "Job 9 WAITING -> CANCELLED (dependency Job 8 CANCELLED)."
check "a job depending on an already failed job is cancelled at once" "cancelled at once"
check "status of a cascaded job"             "\[Job 9\] Status: CANCELLED"

# order: job 2 must wake before job 3 (it depends on 2), both after job 1 completed
l1=$(grep -n 'Job 1 COMPLETED' "$OUT/client.log" | head -1 | cut -d: -f1)
l2=$(grep -n 'Job 2 moved from WAITING' "$OUT/client.log" | head -1 | cut -d: -f1)
l3=$(grep -n 'Job 3 moved from WAITING' "$OUT/client.log" | head -1 | cut -d: -f1)
if [ -n "$l1" ] && [ -n "$l2" ] && [ -n "$l3" ] && [ "$l1" -lt "$l2" ] && [ "$l2" -lt "$l3" ]; then echo "ok   events come in dependency order"
else echo "FAIL event order ($l1 $l2 $l3)"; fail=1; fi

[ "$fail" = 0 ] || { for f in scheduler client; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
