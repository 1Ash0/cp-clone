#!/usr/bin/env bash
# Discovery end to end, on one machine:
#   1. a worker with no address finds the scheduler over UDP
#   2. a client with no address finds it too
#   3. nobody answers on the discovery port: the worker uses the fallback (after 3 x 2 s)
#   4. nobody answers and there is no fallback: the worker reports it and exits
# For the real thing, repeat 1 and 2 on two machines on a hotspot.
#
#   make && bash tests/scripts/discovery.sh
set -u
cd "$(dirname "$0")/../.."

TCP=${TCP:-18300}
UDP=${UDP:-19300}
OUT=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$OUT"' EXIT

./scheduler "$TCP" FIFO -discovery-port "$UDP" >"$OUT/scheduler.log" 2>&1 &
sleep 0.4

fail=0
check() {   # check <description> <file> <pattern>
    if grep -q "$3" "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi
}

# 1. worker, discovery only
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 256 -discovery-port "$UDP" >"$OUT/w1.log" 2>&1 &
sleep 1
check "worker found the scheduler by UDP" "$OUT/w1.log" "Scheduler found at .*:$TCP"
check "worker registered"                 "$OUT/scheduler.log" "Worker 1001 connected"

# 2. client, discovery only
( sleep 1; echo exit ) | ./client -user disc -discovery-port "$UDP" >"$OUT/c1.log" 2>&1
check "client found the scheduler by UDP" "$OUT/c1.log" "Scheduler found at .*:$TCP"
check "client logged in"                  "$OUT/scheduler.log" "Client 'disc' connected"

# 3. wrong discovery port, fallback given: takes the full 3 x 2 s
env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker 127.0.0.1 "$TCP" -cores 1 -ram 256 -discovery-port "$((UDP+1))" >"$OUT/w2.log" 2>&1 &
sleep 8
check "fallback used after discovery failed" "$OUT/w2.log" "No discovery reply, using fallback 127.0.0.1:$TCP"
check "fallback worker registered"           "$OUT/scheduler.log" "Worker 1002 connected"

# 4. wrong discovery port, no fallback: error and exit
timeout 15 env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker -cores 1 -ram 256 -discovery-port "$((UDP+1))" >"$OUT/w3.log" 2>&1
rc=$?
check "no reply and no fallback is reported" "$OUT/w3.log" "no discovery reply and no fallback"
if [ "$rc" = 1 ]; then echo "ok   ...and the worker exits with status 1"; else echo "FAIL exit status was $rc"; fail=1; fi

[ "$fail" = 0 ] || { for f in scheduler w1 c1 w2 w3; do echo "--- $f.log"; cat "$OUT/$f.log"; done; }
exit "$fail"
