# Test report: sample evaluation and extra checks

Date: 2 December 2026. Code under test: `main` plus the fixes listed in section 3. Everything below was run on Linux (WSL2), as an ordinary user, with both the plain build (`make CFLAGS_EXTRA=-Werror`, 0 warnings) and the sanitizer build (`make SAN=1 CFLAGS_EXTRA=-Werror`, AddressSanitizer + UBSan).

## 1. Result at a glance

| Suite | What it is | Result |
|---|---|---|
| **Sample evaluation** (`tests/scripts/sample.sh`) | Every section of `sample_test/TEST.md` replayed against the real scheduler, workers and clients, with the provided programs | **89 / 89 checks, 14 / 14 sections**, on plain and sanitizer builds |
| Unit tests | 25 programs against the real code | **179 / 179** (was 175; 4 new) on both builds |
| Scenario scripts | 18 end-to-end scripts, one per feature | **18 / 18** on both builds |
| Robustness and stress (`tests/scripts/robust.py`) | fuzzing, limits, concurrency, 30 MB program, huge output, command lines, SIGTERM | **94 / 94**, sanitizer build, no sanitizer report in any scheduler or worker log |
| Soak (`tests/scripts/soak.sh`) | 2 workers busy for 240 s | **0 false warnings** (before the fix: about one per 90 s) |

## 2. The sample evaluation, section by section

Each expectation is from `sample_test/TEST.md`; "Observed" is what the harness saw.

| Section | Expected | Observed |
|---|---|---|
| Setup (2, 3, 6) | `nodes`, submit `long`, `logs <id> -f` | Table shows `1001 ALIVE 1 / 1 1024 / 1024`; lines stream live; footer `-- Job 1 finished --`; `[Event] Job 1 COMPLETED successfully.` PASS |
| FIFO (4B) | first three in submission order; job 4 (4 cores on a 1-core worker) blocks job 5; cancel 4, then 5 runs | Start order 1, 2, 3; 4 and 5 stay queued; after `cancel 4`, job 5 runs and completes. PASS |
| PRIORITY (4B) | order 1, 3, 5, 2; job 4 stays queued | Exactly 1, 3, 5, 2; job 4 never started. PASS |
| Aging (4B) | scheduler log shows `Job <B> aged: ...`; completion order A, B, C | `Job 2 aged: priority 3 -> 2 after 10s in the queue`; order A, B, C. PASS (**needed a fix**, see 3.3) |
| Heartbeat (4C) | `RUNNING -> LOST -> QUEUED`, worker `SUSPECTED ... DEAD` | `Worker N -> SUSPECTED (missed heartbeat)`, `Worker N -> DEAD (3 missed heartbeats)`, `Job 1 RUNNING -> LOST -> QUEUED`, events SUSPECTED, DEAD, `(attempt 1) moved back to QUEUED`, `(attempt 2) RUNNING`. PASS (**needed fixes**, 3.4 and 3.6) |
| Load-aware (4D) | two jobs on different workers | `Job 2 -> Worker 1002 (chosen over 1001: idle vs busy)`. PASS |
| Limits (5): spin | timeout exceeded | `Wall-clock timeout exceeded (3s limit)`. PASS |
| segv | segmentation fault | `Terminated by signal 11 (SIGSEGV - Segmentation Fault)`. PASS |
| leak | memory limit exceeded | `Memory limit exceeded (100MB limit)`. PASS (**needed a fix**, 3.2) |
| forkbomb | resources exceeded | The job's own message `fork() failed after N children (Resource temporarily unavailable)`; reported `Exited with code 1`; no children left behind. PASS (see caveat in section 5) |
| exit3, nap | exit code 3; killed by the wall clock only | `Exited with code 3`; nap with `-time 3` ends with `Wall-clock timeout exceeded (3s limit)`. PASS |
| Dependencies (8) | WAITING then QUEUED; failed dependency cancels; group dependency | `Job submitted (WAITING on Job 1)`; `moved from WAITING to QUEUED (dependency satisfied)`; dependent of `exit3` CANCELLED; `-depends-on g3` waits on both group members; unknown job and group rejected. PASS |
| Drain (9) | `nodes` shows DRAINING | `2 DRAINING`; new jobs avoid it; leaves cleanly with no warning. PASS |
| Preemption (10) | first job preempted, second runs, first resumes | `Job 1 preempted ... by Job 2`; Job 2 completes; `Job 1 RUNNING on Worker 1001` again with no attempt used; completes. PASS |
| Fair share (11) | 3rd job skipped, 4th runs | `Skipping Job 3 (user a1, quota exceeded) in favor of Job 4 (user a2)`; job 4 ran first. PASS |
| Cron (12) | `-every 5`, `cancel-cron` | template id 1; copies at once and every 5 s; `crons` lists it; no copies after cancel; second cancel and unknown id give clear errors. PASS |
| Caching (13) | A, B to W2; C to W1 (idle vs busy); D to W2 (cached) | A sent in full to W2; B `already cached ... not sending`; `Job 3 -> Worker 1001 (chosen over 1002: idle vs busy)`; `Job 4 -> Worker 1002 (chosen over 1001: binary cached vs not cached, both busy)`. PASS (**needed a fix**, 3.7) |
| Migration (14) | resume on the other worker from the checkpoint | `status` shows `- Checkpoint: #N`; `Migrating Job 1 off Worker X. It will resume from checkpoint #N.`; event `... resumes from checkpoint #N`; `Job 1 RUNNING on Worker Y`; the job prints `RESUMED from saved step 10`. PASS |

## 3. Defects found and fixed

Nine of these were found by this testing (3.1 to 3.9) and one earlier the same day (3.10). Each has a regression test.

| # | Defect | Found by | Fix | Test |
|---|---|---|---|---|
| 3.1 | **False `SUSPECTED` warnings on a healthy worker** (about one per 90 s, even idle). The worker's heartbeat used whole-second timing, so the gap between beats varied from 1.1 to 2.5 s and the scheduler sometimes counted a miss | idle probe | Worker beats on an absolute millisecond schedule (monotonic clock); scheduler judges silence in milliseconds with a 0.5 s grace (SUSPECTED at 2.5 s, DEAD at 6.5 s) and checks four times a second | `test_health` (2 new), `soak.sh` |
| 3.2 | **`leak` was reported as a wall-clock timeout, not a memory kill.** `RLIMIT_AS` only made `malloc` fail and the program slept on | sample `leak` | Watchdog: kill when resident memory exceeds `-ram`, or (Linux) the address space is within 15% of the limit; report `Memory limit exceeded (NMB limit)`. Not judged in a job's first second (the child is still a copy of the worker) | `sample.sh limits` |
| 3.3 | No `Job <id> aged: ...` log line, which the aging test relies on | TEST.md | Logged once per aging step: `Job 2 aged: priority 3 -> 2 after 10s in the queue` | `test_schedule` (new), `sample.sh aging` |
| 3.4 | Log lines did not match the spec's examples | spec section 7 | `Worker 1001 -> DEAD (3 missed heartbeats)`, `Job 2 RUNNING -> LOST -> QUEUED`, `Job 3 RUNNING -> CANCELLED (kill sent, requested by mdot)` | `sample.sh heartbeat` |
| 3.5 | After a migration or preemption the event said `(attempt 2)`, but those do not use an attempt (spec example shows no tag) | spec section 14 | The tag counts attempts used, not runs | `sample.sh preempt/migrate` |
| 3.6 | A worker that was killed (`kill -9`, closed socket) went DEAD at once, with no SUSPECTED event, unlike the spec's example sequence and "once the dead-worker timeout passes" | spec 4C, 14 | A dropped connection goes down the same ladder: SUSPECTED at ~2.5 s, DEAD at ~6.5 s; no job is sent to it meanwhile | `sample.sh heartbeat` |
| 3.7 | Two jobs for the same program submitted back to back both sent the whole file | caching scenario | The transfer starts at assignment, so a small program is recorded before the next job is placed (the second job sends only the hash) | `test_transfer` (new), `sample.sh cache` |
| 3.8 | A 32-character username on the wire was cut to 31 characters and accepted | fuzzer | Rejected (`BAD_USERNAME`) | `robust.py fuzz` |
| 3.9 | `SIGTERM`/`SIGHUP` on a worker killed it instantly and left its jobs running as orphans | review | The worker kills its jobs and exits 0; the scheduler then runs the normal SUSPECTED, DEAD, rescue path | `robust.py term` |
| 3.10 | Jobs inherited the worker's scheduler socket and stdin (fixed earlier, commit `9d3b3b0`) | review | stdin `/dev/null`, descriptors above stderr closed | `isolation.sh` + `tests/src/inherit.c` |

Also changed: job time limits now use the monotonic clock (before, a limit could fire up to a second early).

## 4. Extra checks from our side (beyond the provided tests)

- **Fuzzing** (200 connections of random bytes; every message type with wrong lengths, before and after login; absurd frame length; unknown type; lying hash counts; one byte at a time; several frames in one packet; invalid usernames; 900 simultaneous connections): the scheduler never crashed and no sanitizer report appeared.
- **Queue limit**: with no workers, 1024 submits accepted, the 1025th and 1026th get `QUEUE_FULL`; cancel frees exactly one slot; `nodes` answers instantly with 1024 jobs queued.
- **Concurrency**: 20 clients x 25 submits at once: 500 distinct job ids, all 500 completed in about 1 s, every worker back to all cores and RAM free, no job directories left.
- **30 MB program**: delivered and run in about 7 s on the sanitizer build, `nodes` stayed responsive during the transfer, the second run sent only the hash.
- **3 MB of output**: job completes; `logs` returns the newest 64 KB with the "older output dropped" note.
- **Command lines**: every bad scheduler, worker and client invocation gives a usage error with exit code 2; clamping warnings for cores and RAM; GPUs not clamped; discovery fallback and no-fallback messages; log format `[HH:MM:SS] [TAG]`.
- **Soak**: 240 s, two busy workers: 0 SUSPECTED, 0 DEAD, 0 requeues.
- **Cleanup**: after every suite there are no stray job processes and no `/tmp/osn_job_*` folders.

## 5. What could not be verified, and caveats

1. **Privilege dropping needs `sudo`; it was not run here** (sudo asks for a password in this environment). Run once yourself: `bash tests/scripts/isolation.sh` (it uses `sudo -n`, so run `sudo -v` first). It covers the `writer` and `forkbomb` jobs as user `nobody`.
2. **forkbomb wording.** The sample expects "resources exceeded". We report what the OS tells us: the job exits with code 1 after `fork()` fails with "Resource temporarily unavailable". Without sudo the fork fails at once; under sudo it fails after about 60 children. If a grader needs the literal words "resources exceeded" this would need a custom diagnosis.
3. **Timing is now 2.5 s / 6.5 s** (SUSPECTED / DEAD) instead of 3 s / 7 s; the spec says "about 2 s / 6 s".
4. **macOS** code paths and the **two-machine** discovery test were not run (single Linux machine).
5. **Open decision for you.** The spec asks for two things the team earlier decided not to do: the shared header in `common/proto.h` with a particular include-guard name, and an extra log line `[OSN_KILLED]` whenever a process is killed, which the spec says the TA's grading script relies on. The sample README also says an automatic grader may be used. If it is, those two items could cost marks. Say the word and they are a few lines each.

## 6. How to re-run everything

```bash
make clean && make CFLAGS_EXTRA=-Werror && make tests && make unit && make test      # build, 25 unit programs
make -C sample_test                                                                   # the provided sample programs
bash tests/scripts/sample.sh                 # the TEST.md replay, about 3 minutes (or: sample.sh fifo aging cache ...)
for s in tests/scripts/*.sh; do case $s in *sample.sh|*soak.sh|*integration*) ;; *) bash $s;; esac; done   # 18 scenarios
make clean && make SAN=1 CFLAGS_EXTRA=-Werror && make SAN=1 tests
python3 tests/scripts/robust.py              # fuzz, queue, stress, bigfile, output, cli, term
bash tests/scripts/soak.sh 240               # stability
```
