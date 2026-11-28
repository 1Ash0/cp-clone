#!/usr/bin/env bash
# Executable caching, end to end.
#
#  Part 1, one worker with a 2 MB cache (OSN_CACHE_SIZE_MB=2) and three ~0.7 MB programs:
#    submit A, B, A, C, B
#      A: full transfer          B: full transfer          A again: cache hit, only the hash
#      C: full transfer, and the cache is over its limit: B (least recently used) is evicted
#      B again: needs a full transfer (it was evicted); the scheduler was told
#    change one byte of A: a new hash, a new transfer
#    delete a cached file behind the worker's back: the job still completes after a re-send
#    restart the worker: it reports what is in its cache folder, so no re-send
#    a bare command (ls) is never transferred
#
#  Part 2, two workers with their own cache folders:
#    the second run of a program goes to the worker that has it (both idle);
#    when that worker is busy and the other idle, it goes to the idle one
#
#   make && make tests && bash tests/scripts/cache.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-19700}
OUT=$(mktemp -d)
PROG=$OUT/progs
mkdir -p "$PROG"
PIDS=()
stop_all() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; pkill -f "$PROG/" 2>/dev/null; }
trap 'stop_all; rm -rf "$OUT"' EXIT

# Three programs of about 0.7 MB (the same small program, padded with different bytes),
# and a long-running one for part 2.
for name in A B C; do
    cp tests/bin/hello "$PROG/$name"
    head -c 700000 /dev/zero | tr '\0' "$(echo $name | tr 'ABC' 'xyz')" >> "$PROG/$name"
    chmod 755 "$PROG/$name"
done
cp tests/bin/spin "$PROG/spin"

fail=0
ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; fail=1; }
count() { grep -c -e "$1" "$2"; }       # count <pattern> <file>
J="-cores 1 -ram 100 -time 20 -prio 2"

# ================= Part 1 =================
D1=$((PORT + 1000))
./scheduler "$PORT" FIFO -discovery-port "$D1" >"$OUT/s1.log" 2>&1 & PIDS+=($!)
sleep 0.4
OSN_CACHE_DIR="$OUT/cache1" OSN_CACHE_SIZE_MB=2 ./worker -cores 2 -ram 1024 -discovery-port "$D1" >"$OUT/w1.log" 2>&1 & W1=$!; PIDS+=($W1)
sleep 1

run_client() {   # run_client <logfile> <commands...>: one command per argument, 1.2 s apart
    local log=$1; shift
    ( sleep 0.3; for c in "$@"; do echo "$c"; sleep 1.2; done; echo exit ) | ./client -user cc -discovery-port "$D1" >"$log" 2>&1
}

run_client "$OUT/c1.log" \
    "submit $PROG/A $J" "submit $PROG/B $J" "submit $PROG/A $J" "submit $PROG/C $J" "submit $PROG/B $J" \
    "submit ls $J"

[ "$(count 'COMPLETED successfully' "$OUT/c1.log")" = 6 ] && ok "all six jobs completed" || bad "not all jobs completed ($(count 'COMPLETED successfully' "$OUT/c1.log") of 6)"
[ "$(count "sent $PROG/" "$OUT/s1.log")" = 4 ] && ok "four full transfers: A, B, C, and B again" || bad "wrong number of transfers: $(count "sent $PROG/" "$OUT/s1.log")"
grep -q "Job 3: $PROG/A already cached" "$OUT/s1.log" && ok "the second A was a cache hit, only the hash was sent" || bad "no cache hit for the second A"
first_evicted=$(grep "evicting" "$OUT/w1.log" | head -1)
echo "$first_evicted" | grep -q "/B\." && ok "when C arrived, B (least recently used) was evicted, not A" || bad "the first eviction was not B: $first_evicted"
grep -q "sent $PROG/B .*Worker 1001" "$OUT/s1.log" && [ "$(grep -c "Job 5: sent $PROG/B" "$OUT/s1.log")" = 1 ] && ok "B needed a full transfer again after the eviction" || bad "job 5 did not re-send B"
grep -q "Worker 1001 reports 2 program" "$OUT/s1.log" && ok "the worker told the scheduler what it still has" || bad "no cache report after the eviction"
grep -q "sent ls" "$OUT/s1.log" && bad "a bare command was transferred" || ok "a bare command (ls) is run by name, nothing transferred"

# one byte changes: a new hash, a new transfer
echo "x" >> "$PROG/A"
before=$(count "sent $PROG/" "$OUT/s1.log")
run_client "$OUT/c2.log" "submit $PROG/A $J"
after=$(count "sent $PROG/" "$OUT/s1.log")
[ "$after" = $((before + 1)) ] && ok "one changed byte: a new hash and a full transfer" || bad "changed program was not re-sent"

# a cached file disappears behind the worker's back (A, the program just stored: it is surely there)
rm -f "$OUT"/cache1/A.*
run_client "$OUT/c3.log" "submit $PROG/A $J"
grep -q "has disappeared from the cache folder" "$OUT/w1.log" && ok "the worker noticed the missing file" || bad "missing file not noticed"
grep -q "Worker 1001 does not have .* after all, sending it" "$OUT/s1.log" && ok "the scheduler dropped the hash and re-sent the file" || bad "no re-send after NEED_BINARY"
grep -q "COMPLETED successfully" "$OUT/c3.log" && ok "the job still completed" || bad "the job did not complete after the re-send"
grep -q "FAILED" "$OUT/c3.log" && bad "the missing file counted as a failure" || ok "no failed attempt"

# the worker restarts: it reports its folder when it registers
kill "$W1"; wait "$W1" 2>/dev/null
sleep 1
OSN_CACHE_DIR="$OUT/cache1" OSN_CACHE_SIZE_MB=2 ./worker -cores 2 -ram 1024 -discovery-port "$D1" >"$OUT/w1b.log" 2>&1 & W1=$!; PIDS+=($W1)
sleep 1.5
grep -q "program(s) already in it" "$OUT/w1b.log" && ok "the restarted worker scanned its cache folder" || bad "no scan on restart"
grep -q "Worker 1002 already has [1-9] program" "$OUT/s1.log" && ok "and told the scheduler when it registered" || bad "the restarted worker did not report its cache"
before=$(count "sent $PROG/" "$OUT/s1.log")
run_client "$OUT/c4.log" "submit $PROG/A $J"
after=$(count "sent $PROG/" "$OUT/s1.log")
[ "$after" = "$before" ] && grep -q "COMPLETED successfully" "$OUT/c4.log" && ok "a program in the surviving cache runs without a re-send" || bad "the restart lost the cache"

stop_all; PIDS=(); sleep 0.5

# ================= Part 2 =================
D2=$((PORT + 1001))
P2=$((PORT + 1))
./scheduler "$P2" FIFO -discovery-port "$D2" >"$OUT/s2.log" 2>&1 & PIDS+=($!)
sleep 0.4
OSN_CACHE_DIR="$OUT/cacheA" ./worker -cores 2 -ram 1024 -discovery-port "$D2" >"$OUT/wa.log" 2>&1 & PIDS+=($!)
sleep 0.8
OSN_CACHE_DIR="$OUT/cacheB" ./worker -cores 2 -ram 1024 -discovery-port "$D2" >"$OUT/wb.log" 2>&1 & PIDS+=($!)
sleep 1
D1=$D2
( sleep 0.3
  echo "submit $PROG/B $J"; sleep 1.5          # job 1: both idle: lowest id (1001), which now caches B
  echo "submit $PROG/B $J"; sleep 1.5          # job 2: both idle: 1001 has it
  echo "submit $PROG/spin -cores 1 -ram 100 -time 4 -prio 2"; sleep 0.5   # job 3 keeps 1001 busy
  echo "submit $PROG/B $J"; sleep 2            # job 4: 1001 has it but is busy; 1002 is idle
  echo exit ) | ./client -user cc -discovery-port "$D2" >"$OUT/c5.log" 2>&1

grep -q "Job 2 -> Worker 1001 (chosen over 1002: binary cached vs not cached, both idle)" "$OUT/s2.log" && ok "both idle: the worker that has the program wins" || bad "cached worker was not preferred"
grep -q "Job 4 -> Worker 1002 (chosen over 1001: idle vs busy)" "$OUT/s2.log" && ok "busy with the program loses to idle without it" || bad "idle did not beat busy-with-cache"
grep -q "Job 4: sent $PROG/B .* -> Worker 1002" "$OUT/s2.log" && ok "and the idle worker got the full program" || bad "no transfer to the idle worker"
grep -q "Job 2: $PROG/B already cached" "$OUT/s2.log" && ok "the preferred worker needed only the hash" || bad "job 2 was not a cache hit"

[ "$fail" = 0 ] || { for f in s1 w1 w1b c1 c3 s2 c5; do echo "--- $f.log"; cat "$OUT/$f.log" 2>/dev/null; done; }
exit "$fail"
