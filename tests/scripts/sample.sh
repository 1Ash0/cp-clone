#!/usr/bin/env bash
# The sample evaluation (sample_test/TEST.md) replayed end to end, section by section, against
# the real scheduler, workers and clients, with the sample programs from sample_test/.
#
#   make && bash tests/scripts/sample.sh              # all sections
#   bash tests/scripts/sample.sh fifo aging           # only the named sections
#
# Sections: setup fifo priority aging heartbeat load limits deps drain preempt fair cron cache migrate
# Everything runs as the current user (no sudo): privilege dropping is not part of this script.
set -u
set +m                    # no "Killed" notices when we stop the processes
cd "$(dirname "$0")/../.."
[ -d sample_test/src ] || { echo "skip: sample_test/ is not here"; exit 0; }
make -s -C sample_test >/dev/null 2>&1 || { echo "FAIL: could not build sample_test"; exit 1; }

OUT=$(mktemp -d)
PORT=${PORT:-19900}
fail=0
PIDS=()
declare -A FD
ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; fail=1; }

cleanup() {
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill -9 "$p" 2>/dev/null; done
    pkill -9 -x nap 2>/dev/null; pkill -9 -x long 2>/dev/null; pkill -9 -x hold 2>/dev/null
    pkill -9 -x counter 2>/dev/null; pkill -9 -x spin 2>/dev/null; pkill -9 -x leak 2>/dev/null
    pkill -9 -x forkbomb 2>/dev/null
    rm -rf /tmp/osn_job_* 2>/dev/null
}
trap 'cleanup; [ -n "${KEEP:-}" ] && echo "logs kept in $OUT" || rm -rf "$OUT"' EXIT

# ---------------------------------------------------------------- helpers
SCHED_LOG=""
start_sched() {           # start_sched <name> <FIFO|PRIORITY>
    PORT=$((PORT + 1))
    SCHED_LOG=$OUT/$1.sched.log
    ./scheduler "$PORT" "$2" -discovery-port $((PORT + 1000)) >"$SCHED_LOG" 2>&1 &
    SPID=$!; PIDS+=("$SPID"); disown "$SPID"; sleep 0.4
}
start_worker() {          # start_worker <name> <cores> <ram>   (stdin is a pipe: `say w1 drain` works)
    mkdir -p "$OUT/cache-$1"
    mkfifo "$OUT/$1.in"; exec {t}<>"$OUT/$1.in"; FD[$1]=$t
    OSN_CACHE_DIR="$OUT/cache-$1" ./worker 127.0.0.1 "$PORT" -cores "$2" -ram "$3" -discovery-port $((PORT + 1000)) \
        <&"${FD[$1]}" >"$OUT/$1.log" 2>&1 &
    local pid=$!; eval "WPID_$1=$pid"; PIDS+=("$pid"); disown "$pid"; sleep 0.6
}
start_client() {          # start_client <name> <user>
    mkfifo "$OUT/$1.in"; exec {t}<>"$OUT/$1.in"; FD[$1]=$t
    ./client 127.0.0.1 "$PORT" -user "$2" -discovery-port $((PORT + 1000)) <&"${FD[$1]}" >"$OUT/$1.log" 2>&1 &
    local pid=$!; PIDS+=("$pid"); disown "$pid"; sleep 0.5
}
say() { echo "$2" >&"${FD[$1]}"; }                      # type a line into a client (or a worker)
wait_for() {              # wait_for <file> <extended-regex> [seconds]
    local i; for ((i = 0; i < ${3:-20} * 10; i++)); do grep -qE -e "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done; return 1
}
check()   { if wait_for "$2" "$3" "${4:-8}"; then ok "$1"; else bad "$1   (looked for: $3 in $(basename "$2"))"; fi; }
absent()  { if grep -qE -e "$3" "$2" 2>/dev/null; then bad "$1   (found: $3)"; else ok "$1"; fi; }
lineno()  { grep -nE -e "$2" "$1" | head -1 | cut -d: -f1; }
order()   {               # order <desc> <file> <pat1> <pat2> ...   each pattern must appear after the previous one
    local desc=$1 f=$2; shift 2; local prev=0 p n
    for p in "$@"; do
        n=$(lineno "$f" "$p"); if [ -z "$n" ] || [ "$n" -le "$prev" ]; then bad "$desc   (out of order at: $p)"; return; fi; prev=$n
    done; ok "$desc"
}
stop_all() {              # end of a section: kill what it started, close its pipes
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill -9 "$p" 2>/dev/null; done; PIDS=()
    local k; for k in "${!FD[@]}"; do eval "exec ${FD[$k]}>&-"; done; FD=()
    rm -f "$OUT"/*.in
    rm -rf "$OUT"/cache-w1 "$OUT"/cache-w2   # every section starts with empty program caches (TEST.md: rm -rf cache)
    cleanup; sleep 0.5
}
J="-cores 1 -ram 50 -time 10"
WANT=" ${*:-setup fifo priority aging heartbeat load limits deps drain preempt fair cron cache migrate} "
section() { [[ "$WANT" == *" $1 "* ]] && { echo "== $1"; return 0; } || return 1; }

# ---------------------------------------------------------------- Setup (sections 2, 3, 6)
if section setup; then
    start_sched s FIFO; start_worker w1 1 1024; start_client c lordz
    say c "nodes"
    check "nodes lists the worker"         "$OUT/c.log" "1001 +ALIVE +1 / 1 +1024 / 1024"
    say c "submit ./sample_test/long -cores 1 -ram 50 -time 20 -prio 2"
    check "job submitted, id 1"            "$OUT/c.log" "Job ID assigned: 1"
    check "event: RUNNING on Worker 1001"  "$OUT/c.log" "\[Event\] Job 1 RUNNING on Worker 1001\."
    say c "logs 1 -f"
    check "live output follows"            "$OUT/c.log" "long: second 3 of 8"
    check "follow ends with the footer"    "$OUT/c.log" "-- Job 1 finished --" 15
    check "event: COMPLETED"               "$OUT/c.log" "\[Event\] Job 1 COMPLETED successfully\."
    say c "status 1"
    check "status shows the user"          "$OUT/c.log" "\[Job 1\] User: lordz"
    stop_all
fi

# ---------------------------------------------------------------- FIFO (4B)
if section fifo; then
    start_sched s FIFO; start_worker w1 1 1024; start_client c lordz
    say c "submit ./sample_test/medium -cores 1 -ram 50 -time 10 -prio 3"
    say c "submit ./sample_test/quick  -cores 1 -ram 50 -time 10 -prio 3"
    say c "submit ./sample_test/quick  -cores 1 -ram 50 -time 10 -prio 1"
    say c "submit ./sample_test/quick  -cores 4 -ram 50 -time 10 -prio 2"
    say c "submit ./sample_test/quick  -cores 1 -ram 50 -time 10 -prio 2"
    check "first three run in submission order" "$SCHED_LOG" "Job 3 RUNNING -> COMPLETED" 20
    order "start order 1, 2, 3" "$SCHED_LOG" "Job 1 QUEUED -> RUNNING" "Job 2 QUEUED -> RUNNING" "Job 3 QUEUED -> RUNNING"
    sleep 1
    absent "job 4 (4 cores on a 1-core worker) stays queued" "$SCHED_LOG" "Job 4 QUEUED -> RUNNING"
    absent "job 5 waits behind it (FIFO never skips ahead)"    "$SCHED_LOG" "Job 5 QUEUED -> RUNNING"
    say c "status 4"
    check "status of the queued job"            "$OUT/c.log" "\[Job 4\] Status: QUEUED"
    check "and it is not assigned"              "$OUT/c.log" "\[Job 4\] Assigned to: None"
    say c "cancel 4"
    check "cancel the 4th"                      "$OUT/c.log" "\[Event\] Job 4 QUEUED -> CANCELLED \(requested by lordz\)\."
    check "then the 5th runs"                   "$SCHED_LOG" "Job 5 RUNNING -> COMPLETED" 12
    stop_all
fi

# ---------------------------------------------------------------- PRIORITY (4B)
if section priority; then
    start_sched s PRIORITY; start_worker w1 1 1024; start_client c lordz
    say c "submit ./sample_test/medium -cores 1 -ram 50 -time 10 -prio 3"
    say c "submit ./sample_test/quick  -cores 1 -ram 50 -time 10 -prio 3"
    say c "submit ./sample_test/quick  -cores 1 -ram 50 -time 10 -prio 1"
    say c "submit ./sample_test/quick  -cores 4 -ram 50 -time 10 -prio 2"
    say c "submit ./sample_test/quick  -cores 1 -ram 50 -time 10 -prio 2"
    check "job 2 (the last to run) completes" "$SCHED_LOG" "Job 2 RUNNING -> COMPLETED" 25
    order "start order 1, 3, 5, 2" "$SCHED_LOG" "Job 1 QUEUED -> RUNNING" "Job 3 QUEUED -> RUNNING" "Job 5 QUEUED -> RUNNING" "Job 2 QUEUED -> RUNNING"
    absent "job 4 stays queued" "$SCHED_LOG" "Job 4 QUEUED -> RUNNING"
    stop_all
fi

# ---------------------------------------------------------------- Aging (4B)
if section aging; then
    start_sched s PRIORITY; start_worker w1 1 1024; start_client c lordz
    say c "submit ./sample_test/hold  -cores 1 -ram 50 -time 20 -prio 1"      # A = job 1
    say c "submit ./sample_test/quick -cores 1 -ram 50 -time 10 -prio 3"      # B = job 2
    check "scheduler logs: Job 2 aged"  "$SCHED_LOG" "Job 2 aged: priority 3 -> 2" 14
    say c "submit ./sample_test/quick -cores 1 -ram 50 -time 10 -prio 2"      # C = job 3
    check "C completes"                 "$SCHED_LOG" "Job 3 RUNNING -> COMPLETED" 30
    order "completion order A, B, C" "$SCHED_LOG" "Job 1 RUNNING -> COMPLETED" "Job 2 RUNNING -> COMPLETED" "Job 3 RUNNING -> COMPLETED"
    stop_all
fi

# ---------------------------------------------------------------- Heartbeat (4C)
if section heartbeat; then
    start_sched s FIFO; start_worker w1 4 1024; start_worker w2 4 1024; start_client c lordz
    say c "submit ./sample_test/nap -cores 1 -ram 50 -time 100 -prio 2"
    check "the nap job runs"        "$OUT/c.log" "\[Event\] Job 1 RUNNING on Worker 100[12]\."
    victim=$(grep -oE 'Job 1 RUNNING on Worker 100[12]' "$OUT/c.log" | grep -oE '100[12]')
    kill -9 "$(eval echo \$WPID_w$((victim - 1000)))"
    check "log: worker -> SUSPECTED"        "$SCHED_LOG" "Worker $victim -> SUSPECTED" 8
    check "log: worker -> DEAD (3 missed)"  "$SCHED_LOG" "Worker $victim -> DEAD \(3 missed heartbeats\)|Worker $victim -> DEAD" 12
    check "log: RUNNING -> LOST -> QUEUED"  "$SCHED_LOG" "Job 1 RUNNING -> LOST -> QUEUED" 4
    order "SUSPECTED, then DEAD, then the rescue" "$SCHED_LOG" "Worker $victim -> SUSPECTED" "Worker $victim -> DEAD" "Job 1 RUNNING -> LOST -> QUEUED"
    check "event: SUSPECTED warning"        "$OUT/c.log" "\[Event\] WARNING: Worker $victim SUSPECTED \(missed heartbeat\)\."
    check "event: DEAD warning"             "$OUT/c.log" "\[Event\] WARNING: Worker $victim DEAD\."
    check "event: moved back to QUEUED"     "$OUT/c.log" "\[Event\] Job 1 \(attempt 1\) moved back to QUEUED\."
    check "event: attempt 2 on the other"   "$OUT/c.log" "\[Event\] Job 1 \(attempt 2\) RUNNING on Worker 100[12]\."
    stop_all
fi

# ---------------------------------------------------------------- Load-aware (4D)
if section load; then
    start_sched s FIFO; start_worker w1 4 1024; start_worker w2 4 1024; start_client c lordz
    say c "submit ./sample_test/long -cores 1 -ram 50 -time 100 -prio 2"
    say c "submit ./sample_test/long -cores 1 -ram 50 -time 100 -prio 2"
    check "job 1 placed"  "$SCHED_LOG" "Job 1 -> Worker 1001"
    check "job 2 goes to the idle worker, and says why" "$SCHED_LOG" "Job 2 -> Worker 1002 \(chosen over 1001: idle vs busy\)"
    stop_all
fi

# ---------------------------------------------------------------- Limiting a job (5)
if section limits; then
    start_sched s FIFO; start_worker w1 4 1024; start_client c lordz
    say c "submit ./sample_test/spin     -cores 1 -ram 50  -time 3  -prio 2"
    check "spin: timeout exceeded"        "$OUT/c.log" "\[Event\] Job 1 FAILED\. Reason: Wall-clock timeout exceeded \(3s limit\)\." 8
    say c "submit ./sample_test/segv     -cores 1 -ram 50  -time 10 -prio 2"
    check "segv: segmentation fault"      "$OUT/c.log" "\[Event\] Job 2 FAILED\. Reason: Terminated by signal 11 \(SIGSEGV - Segmentation Fault\)\."
    say c "submit ./sample_test/leak     -cores 1 -ram 100 -time 60 -prio 2"
    check "leak: memory limit exceeded"   "$OUT/c.log" "\[Event\] Job 3 FAILED\. Reason: Memory limit exceeded \(100MB limit\)\." 25
    say c "submit ./sample_test/forkbomb -cores 1 -ram 50  -time 20 -prio 2"
    check "forkbomb: resources exceeded (fork refused)" "$OUT/c.log" "\[Event\] Job 4 FAILED\. Reason: Exited with code 1" 25
    say c "logs 4"
    check "forkbomb: the job saw EAGAIN"  "$OUT/c.log" "fork\(\) failed after [0-9]+ children \(Resource temporarily unavailable\)"
    say c "submit ./sample_test/exit3    -cores 1 -ram 50  -time 10 -prio 2"
    check "exit3: exit code 3"            "$OUT/c.log" "\[Event\] Job 5 FAILED\. Reason: Exited with code 3\."
    say c "submit ./sample_test/nap      -cores 1 -ram 50  -time 3  -prio 2"
    check "nap -time 3: only the wall clock can stop it" "$OUT/c.log" "\[Event\] Job 6 FAILED\. Reason: Wall-clock timeout exceeded \(3s limit\)\." 8
    sleep 1
    if pgrep -x forkbomb >/dev/null || pgrep -x leak >/dev/null || pgrep -x spin >/dev/null || pgrep -x nap >/dev/null; then bad "stray job processes"; else ok "no stray job processes"; fi
    if ls -d /tmp/osn_job_* >/dev/null 2>&1; then bad "job directories left behind"; else ok "job directories removed"; fi
    stop_all
fi

# ---------------------------------------------------------------- Dependencies (8)
if section deps; then
    start_sched s FIFO; start_worker w1 4 1024; start_client c lordz
    say c "submit ./sample_test/medium -cores 1 -ram 50 -time 10 -prio 2"
    say c "submit ./sample_test/medium -cores 1 -ram 50 -time 10 -prio 2 -depends-on 1"
    check "dependent is WAITING"            "$OUT/c.log" "\[Client\] Job submitted \(WAITING on Job 1\)\."
    check "event: dependency completed"     "$OUT/c.log" "\[Event\] Job 1 COMPLETED successfully\." 10
    check "event: WAITING to QUEUED"        "$OUT/c.log" "\[Event\] Job 2 moved from WAITING to QUEUED \(dependency satisfied\)\."
    check "then it runs and completes"      "$OUT/c.log" "\[Event\] Job 2 COMPLETED successfully\." 10
    echo "-- failed dependency"
    say c "submit ./sample_test/exit3 -cores 1 -ram 50 -time 10 -prio 2"
    say c "submit ./sample_test/quick -cores 1 -ram 50 -time 10 -prio 2 -depends-on 3"
    check "dependency failed"               "$OUT/c.log" "\[Event\] Job 3 FAILED\. Reason: Exited with code 3"
    check "the dependent is CANCELLED"      "$OUT/c.log" "Job 4 (WAITING )?-> CANCELLED|Job submitted, but it was cancelled at once"
    say c "status 4"
    check "status says CANCELLED"           "$OUT/c.log" "\[Job 4\] Status: CANCELLED"
    echo "-- group dependency"
    say c "submit ./sample_test/medium -cores 1 -ram 50 -time 10 -prio 2 -group 3"
    say c "submit ./sample_test/medium -cores 1 -ram 50 -time 10 -prio 2 -group 3"
    say c "submit ./sample_test/quick  -cores 1 -ram 50 -time 10 -prio 2 -depends-on g3"
    check "the group dependent waits on both" "$OUT/c.log" "WAITING on Jobs 5, 6"
    check "and runs after both finished"    "$OUT/c.log" "\[Event\] Job 7 COMPLETED successfully\." 20
    order "job 7 completed after jobs 5 and 6" "$SCHED_LOG" "Job 5 RUNNING -> COMPLETED" "Job 6 RUNNING -> COMPLETED" "Job 7 RUNNING -> COMPLETED"
    say c "submit ./sample_test/quick -cores 1 -ram 50 -time 10 -prio 2 -depends-on 99"
    check "unknown dependency rejected"     "$OUT/c.log" "Job 99 does not exist"
    say c "submit ./sample_test/quick -cores 1 -ram 50 -time 10 -prio 2 -depends-on g77"
    check "unknown group rejected"          "$OUT/c.log" "Group 77 does not exist"
    stop_all
fi

# ---------------------------------------------------------------- Drain (9)
if section drain; then
    start_sched s FIFO; start_worker w1 4 1024; start_client c lordz; start_worker w2 4 1024
    say c "submit ./sample_test/nap -cores 1 -ram 50 -time 100 -prio 2"
    check "the nap job runs" "$OUT/c.log" "\[Event\] Job 1 RUNNING on Worker 100[12]\."
    victim=$(grep -oE 'Job 1 RUNNING on Worker 100[12]' "$OUT/c.log" | grep -oE '100[12]')
    name=w$((victim - 1000))
    say "$name" "drain"
    check "worker: draining initiated locally" "$OUT/$name.log" "\[WORKER $victim\] Draining initiated locally\."
    say c "nodes"
    check "nodes shows DRAINING" "$OUT/c.log" "$victim +DRAINING"
    say c "submit ./sample_test/quick -cores 1 -ram 50 -time 10 -prio 2"
    other=$((victim == 1001 ? 1002 : 1001))
    check "new jobs avoid the draining worker" "$SCHED_LOG" "Job 2 -> Worker $other"
    say c "cancel 1"
    check "after its job ended the worker leaves cleanly" "$OUT/$name.log" "Drain complete \(0 active jobs\)\. Exiting gracefully\." 10
    absent "a drained worker is not reported as failed" "$OUT/c.log" "WARNING: Worker $victim"
    stop_all
fi

# ---------------------------------------------------------------- Preemption (10)
if section preempt; then
    start_sched s PRIORITY; start_worker w1 4 1024; start_client c lordz
    say c "submit ./sample_test/long  -cores 4 -ram 50 -time 100 -prio 3 -preemptible"
    say c "submit ./sample_test/hello -cores 4 -ram 50 -time 10  -prio 1"
    check "first job preempted"        "$OUT/c.log" "\[Event\] Job 1 preempted on Worker 1001 by Job 2 and moved back to QUEUED\."
    check "second job runs"            "$OUT/c.log" "\[Event\] Job 2 RUNNING on Worker 1001\."
    check "second job completes"       "$OUT/c.log" "\[Event\] Job 2 COMPLETED successfully\." 12
    check "first job resumes (no attempt used)" "$OUT/c.log" "\[Event\] Job 1 RUNNING on Worker 1001\."
    order "preempted, taker runs, victim comes back" "$OUT/c.log" "Job 1 preempted" "Job 2 RUNNING" "Job 2 COMPLETED" "Job 1 RUNNING on Worker 1001"
    absent "preemption cost no attempt" "$OUT/c.log" "attempt 2"
    check "first job finally completes" "$OUT/c.log" "\[Event\] Job 1 COMPLETED successfully\." 25
    stop_all
fi

# ---------------------------------------------------------------- Fair share (11)
if section fair; then
    start_sched s FIFO; start_worker w1 4 1024; start_client a1 a1; start_client a2 a2
    say a1 "submit ./sample_test/nap   -cores 3 -ram 50 -time 100 -prio 2"
    say a2 "submit ./sample_test/nap   -cores 1 -ram 50 -time 100 -prio 2"
    sleep 1
    say a1 "submit ./sample_test/hello -cores 1 -ram 50 -time 10 -prio 2"
    say a2 "submit ./sample_test/hello -cores 1 -ram 50 -time 10 -prio 2"
    sleep 1.5
    say a2 "cancel 2"
    check "the 3rd job is skipped (a1 holds 3 of 4 cores), the 4th runs" "$SCHED_LOG" "Skipping Job 3 \(user a1, quota exceeded\) in favor of Job 4 \(user a2\)"
    check "a2's hello runs"       "$OUT/a2.log" "\[Event\] Job 4 COMPLETED successfully\." 10
    order "job 4 ran before job 3" "$SCHED_LOG" "Job 4 QUEUED -> RUNNING" "Job 3 QUEUED -> RUNNING"
    stop_all
fi

# ---------------------------------------------------------------- Cron (12)
if section cron; then
    start_sched s FIFO; start_worker w1 4 1024; start_client c lordz
    say c "submit ./sample_test/hello -cores 1 -ram 50 -time 10 -prio 2 -every 5"
    check "a template id (not a job id)" "$OUT/c.log" "\[Client\] Cron ID assigned: 1"
    check "first copy at once"           "$OUT/c.log" "\[Event\] Cron 1 injected Job 1 \(run #1\)\."
    check "second copy 5 s later"        "$OUT/c.log" "\[Event\] Cron 1 injected Job 2 \(run #2\)\." 9
    say c "crons"
    check "crons lists the template"     "$OUT/c.log" "1 +5s +[0-9]+ +lordz +./sample_test/hello"
    say c "cancel-cron 1"
    check "cancelled"                    "$OUT/c.log" "Recurring job cancelled"
    n=$(grep -c 'Cron 1 injected' "$OUT/c.log"); sleep 7
    [ "$(grep -c 'Cron 1 injected' "$OUT/c.log")" = "$n" ] && ok "no copies after cancel-cron" || bad "copies kept coming"
    say c "cancel-cron 1"
    check "second cancel gives an error" "$OUT/c.log" "already cancelled"
    say c "cancel-cron 42"
    check "unknown template gives an error" "$OUT/c.log" "No such recurring job"
    stop_all
fi

# ---------------------------------------------------------------- Caching (13)
if section cache; then
    start_sched s FIFO; start_worker w1 2 1024; start_worker w2 8 1024; start_client c lordz
    say c "submit ./sample_test/nap  -cores 3 -ram 50 -time 100 -prio 2"       # A
    say c "submit ./sample_test/nap  -cores 3 -ram 50 -time 100 -prio 2"       # B
    say c "submit ./sample_test/hold -cores 1 -ram 50 -time 30  -prio 2"       # C
    say c "submit ./sample_test/nap  -cores 1 -ram 50 -time 100 -prio 2"       # D
    check "A goes to W2 (only one with 3 cores), sent in full" "$SCHED_LOG" "Job 1: sent ./sample_test/nap .* -> Worker 1002"
    check "B goes to W2 (cached)"      "$SCHED_LOG" "Job 2 -> Worker 1002"
    check "B needs no transfer"        "$SCHED_LOG" "Job 2: ./sample_test/nap already cached .* on Worker 1002, not sending"
    check "C goes to W1 (idle vs busy)" "$SCHED_LOG" "Job 3 -> Worker 1001 \(chosen over 1002: idle vs busy\)"
    check "D goes to W2 although it is busier (cached)" "$SCHED_LOG" "Job 4 -> Worker 1002 \(chosen over 1001: binary cached vs not cached, both busy\)"
    stop_all
fi

# ---------------------------------------------------------------- Migration (14)
if section migrate; then
    start_sched s FIFO; start_worker w1 4 1024; start_worker w2 4 1024; start_client c lordz
    say c "submit ./sample_test/counter -cores 1 -ram 50 -time 100 -prio 2"
    check "counter runs" "$OUT/c.log" "\[Event\] Job 1 RUNNING on Worker 100[12]\."
    from=$(grep -oE 'Job 1 RUNNING on Worker 100[12]' "$OUT/c.log" | grep -oE '100[12]')
    sleep 11
    say c "status 1"
    check "status shows a checkpoint" "$OUT/c.log" "- Checkpoint: #[0-9]+, [0-9]+ bytes, saved [0-9]+s ago"
    say c "migrate 1"
    check "migrate announces the checkpoint" "$OUT/c.log" "\[Client\] Migrating Job 1 off Worker $from\. It will resume from checkpoint #[0-9]+\."
    check "event: moved back to QUEUED"      "$OUT/c.log" "\[Event\] Job 1 stopped on Worker $from and moved back to QUEUED; it resumes from checkpoint #[0-9]+\."
    to=$((from == 1001 ? 1002 : 1001))
    check "event: RUNNING on the other worker" "$OUT/c.log" "\[Event\] Job 1 RUNNING on Worker $to\."
    sleep 2
    say c "logs 1"
    check "the job resumed from its saved step" "$OUT/c.log" "RESUMED from saved step (5|10|15)"
    say c "migrate 99"
    check "migrate of an unknown job is an error" "$OUT/c.log" "Not done: No such job"
    stop_all
fi

echo
[ "$fail" = 0 ] && echo "ALL SAMPLE SECTIONS PASSED" || echo "SOME CHECKS FAILED"
exit "$fail"
