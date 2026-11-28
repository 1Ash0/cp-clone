#!/usr/bin/env bash
# Queue order. A 1-core worker is kept busy while two more jobs wait behind it:
# job 2 has priority 3 and was submitted first, job 3 has priority 1.
#   FIFO     must start them in submission order:  1 2 3
#   PRIORITY must let the priority 1 job go first: 1 3 2
#
#   make && make tests && bash tests/scripts/priority.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-18092}
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin
trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN" && cp tests/bin/spin "$BIN/" && chmod 755 "$BIN/spin"

# run <FIFO|PRIORITY> <port>: prints the ids of the jobs in the order they started
run() {
    ./scheduler "$2" "$1" -discovery-port "$(($2 + 1000))" >"$OUT/scheduler.log" 2>&1 &
    local sched=$!
    sleep 0.3
    env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker 127.0.0.1 "$2" -cores 1 -ram 512 -discovery-port "$(($2 + 1000))" >"$OUT/worker.log" 2>&1 &
    local worker=$!
    sleep 0.5

    ( echo "submit $BIN/spin -cores 1 -ram 100 -time 2 -prio 2"   # holds the only core for 2 s
      echo "submit ls -cores 1 -ram 100 -time 5 -prio 3"
      echo "submit ls -cores 1 -ram 100 -time 5 -prio 1"
      sleep 5
      echo "exit" ) | ./client 127.0.0.1 "$2" -user q -discovery-port "$(($2 + 1000))" 2>&1 \
        | grep -o 'Job [0-9]* RUNNING' | awk '{printf "%s ", $2}'

    kill "$sched" "$worker" 2>/dev/null
    wait "$sched" "$worker" 2>/dev/null
}

fail=0
expect() {   # expect <algorithm> <port> <order>
    local got
    got=$(run "$1" "$2")
    if [ "$got" = "$3 " ]; then echo "ok   $1 started jobs in order: $3"
    else echo "FAIL $1 started: '$got' (wanted '$3')"; fail=1; fi
}

expect FIFO     "$PORT"       "1 2 3"
expect PRIORITY "$((PORT+1))" "1 3 2"
exit "$fail"
