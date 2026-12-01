#!/usr/bin/env bash
# Hostile jobs must be contained: an endless loop, a memory hog, a segfault,
# a job that writes outside its directory, a fork bomb, and a job that looks for what it
# inherited from the worker (open descriptors, stdin).
#
# The worker has to run as root (it drops to "nobody" for each job), so this
# uses sudo when it can. Without root the last two checks are skipped, since
# a job is then just you and may write to your own home.
#
#   make && make tests && bash tests/scripts/isolation.sh
set -u
cd "$(dirname "$0")/../.."

PORT=${PORT:-18091}
DPORT=$((PORT + 1000))
OUT=$(mktemp -d)
BIN=/tmp/osn_testbin                       # "nobody" must be able to reach the programs
trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$OUT"' EXIT

mkdir -p "$BIN" && chmod 755 "$BIN"
cp tests/bin/{spin,hog,crash,writer,forker,inherit} "$BIN/" && chmod 755 "$BIN"/*

SUDO=""
if [ "$(id -u)" = 0 ]; then ROOT=1
elif sudo -n true 2>/dev/null; then ROOT=1; SUDO="sudo -n"
else ROOT=0; echo "note: not root, privilege checks will be skipped"; fi

./scheduler "$PORT" FIFO -discovery-port "$DPORT" >"$OUT/scheduler.log" 2>&1 &
sleep 0.3
# The worker's stdin is a pipe that stays open and silent, like an admin's terminal; fd 9 is
# closed for it, so the only things a job could wrongly inherit are the worker's own.
mkfifo "$OUT/admin"; exec 9<>"$OUT/admin"
$SUDO env OSN_CACHE_DIR="$OUT/cache-$RANDOM" ./worker 127.0.0.1 "$PORT" -cores 8 -ram 4096 -discovery-port "$DPORT" <&9 9<&- >"$OUT/worker.log" 2>&1 &
sleep 0.5

J="-cores 1 -ram 512 -time 2 -prio 2"
( echo "submit $BIN/spin $J"      # job 1
  echo "submit $BIN/crash $J"     # job 2
  echo "submit $BIN/hog $J"       # job 3
  echo "submit $BIN/writer $J"    # job 4
  echo "submit $BIN/forker $J"    # job 5
  echo "submit $BIN/inherit $J"   # job 6
  sleep 9
  echo "exit" ) | ./client 127.0.0.1 "$PORT" -user iso -discovery-port "$DPORT" >"$OUT/client.log" 2>&1

fail=0
check() {   # check <description> <pattern>
    if grep -q "$2" "$OUT/client.log"; then echo "ok   $1"
    else echo "FAIL $1"; fail=1; fi
}
skip() { echo "skip $1 (needs root)"; }

check "endless loop stopped"     "Job 1 FAILED. Reason: Wall-clock timeout exceeded (2s limit)"
check "segfault reported"        "Job 2 FAILED. Reason: Terminated by signal 11 (SIGSEGV - Segmentation Fault)"
check "memory hog hit its limit" "Job 3 FAILED. Reason: Exited with code 3"
check "nothing inherited from the worker" "Job 6 COMPLETED"
if [ "$ROOT" = 1 ]; then
    check "writes outside refused" "Job 4 COMPLETED"
    check "fork bomb limited"      "Job 5 COMPLETED"
else
    skip "writes outside refused"; skip "fork bomb limited"
fi

# Everything should be cleaned up once the jobs are over.
if ls -d /tmp/osn_job_* >/dev/null 2>&1; then echo "FAIL job directories left behind"; fail=1
else echo "ok   job directories removed"; fi
if pgrep -x forker >/dev/null; then echo "FAIL forked children left behind"; fail=1
else echo "ok   no stray processes"; fi

[ "$fail" = 0 ] || { echo "--- client.log"; cat "$OUT/client.log"; echo "--- worker.log"; cat "$OUT/worker.log"; }
exit "$fail"
