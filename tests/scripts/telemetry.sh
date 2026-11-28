#!/usr/bin/env bash
# Live telemetry, end to end: a job leaks about 20 MB a second. `status` must
# show its memory climbing while it runs (figures arrive with the heartbeats,
# every 2 s), and its peak once the time limit has stopped it.
#
#   make && make tests && bash tests/scripts/telemetry.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-18900}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -x leak 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/leak "$BIN/" && chmod 755 "$BIN/leak"

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 & PIDS+=($!)
sleep 0.4
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 1024 -discovery-port "$DPORT" >"$OUT/worker.log" 2>&1 & PIDS+=($!)
sleep 1

( echo "submit $BIN/leak -cores 1 -ram 800 -time 9 -prio 2"
  sleep 4;   echo "status 1"     # job has run ~3 s
  sleep 3;   echo "status 1"     # ~6 s: should hold clearly more
  sleep 5;   echo "status 1"     # over (time limit): the peak
  sleep 0.5; echo "exit" ) | ./client -user tm -discovery-port "$DPORT" >"$OUT/client.log" 2>&1 &
PIDS+=($!)
sleep 14

fail=0
ok()   { echo "ok   $1"; }
bad()  { echo "FAIL $1"; fail=1; }

# the three "RAM" lines, in order: live, live, peak
mapfile -t ram < <(grep -o -e '- \(Current\|Peak\) RAM: [0-9]*MB' "$OUT/client.log" | grep -o '[0-9]*MB' | tr -d MB)
mapfile -t faults < <(grep -o -e '- Page Faults: [0-9]*' "$OUT/client.log" | grep -o '[0-9]*$')

if [ "${#ram[@]}" = 3 ]; then ok "status answered three times with a RAM figure"; else bad "got ${#ram[@]} RAM figures, wanted 3"; fi
if [ "${ram[0]:-0}" -gt 0 ]; then ok "a running job shows memory (${ram[0]}MB)"; else bad "no memory shown for the running job"; fi
if [ "${ram[1]:-0}" -gt $(( ${ram[0]:-0} + 20 )) ]; then ok "the leak shows: ${ram[0]}MB then ${ram[1]}MB"; else bad "memory did not climb (${ram[0]:-?} then ${ram[1]:-?})"; fi
if [ "${faults[1]:-0}" -gt "${faults[0]:-0}" ]; then ok "page faults climb too (${faults[0]} then ${faults[1]})"; else bad "page faults did not climb"; fi
if [ "${ram[2]:-0}" -ge 100 ]; then ok "once over, the peak is kept (${ram[2]}MB)"; else bad "peak was ${ram[2]:-?}MB, wanted at least 100"; fi
grep -q -e '- Current RAM: [0-9]*MB / 800MB Limit' "$OUT/client.log" && ok "the figure is shown against the job's limit" || bad "limit not shown"
grep -q -e '- Peak RAM' "$OUT/client.log" && ok "a finished job says Peak, not Current" || bad "no Peak line"
grep -q -e 'Wall-clock timeout exceeded (9s limit)' "$OUT/client.log" && ok "the leak was stopped by the time limit" || bad "no timeout event"

[ "$fail" = 0 ] || { for f in scheduler worker client; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
