# Distributed Compute Cluster

A small compute cluster written in C over plain TCP. Users submit programs
through a **client**; a central **scheduler** queues them and picks a
**worker**, which runs each job under resource limits and sends the output
back.

```
Client ──submit/status/logs──▶ Scheduler ──assign job + binary──▶ Worker
Client ◀──[Event], output──── Scheduler ◀──heartbeats, output──── Worker
```

Clients and workers never talk directly; everything goes through the scheduler.

## Build

Needs a C compiler and `make` (Linux or macOS; on Windows use WSL).

```bash
make                  # builds ./scheduler ./worker ./client at the repo root
make scheduler        # build just one program
make CC=clang         # choose a compiler
make SAN=1            # sanitizers (run `make clean` first)
make unit             # build unit tests tests/unit/*.c into tests/bin/unit/
make test             #  build all, run unit tests
make test-integration #  run tests/scripts/integration.sh (may need sudo; local only)
make clean
```

## Run

```bash
./scheduler 8080 PRIORITY                      # or FIFO
sudo ./worker -cores 4 -ram 2048 -gpu 1        # finds the scheduler by UDP discovery
sudo ./worker 127.0.0.1 8080 -cores 2 -ram 512 # explicit fallback address
./client -user lordz
```

Workers run under `sudo` so they can drop privileges to `nobody` for jobs.
Without root they print a warning and run jobs unprivileged.

### Client commands

```
submit <program> -cores N -ram MB -time SEC -prio 1-3 [-gpu N]
                 [-depends-on 1,2,g3] [-group N] [-every SEC] [-preemptible]
status <id>           state, worker, memory / page faults / CPU time, failure reason
cancel <id>           queued, waiting or running jobs; only the owner
migrate <id>          move a RUNNING job to another worker; it resumes from its last checkpoint
logs <id> [-f]        what the job printed; -f follows live (Ctrl+C returns to the prompt)
nodes                 the workers and their free cores, RAM, GPUs
crons / cancel-cron <id>   recurring jobs (`submit ... -every SEC`)
```

`<program>` is either a bare command found in PATH (`ls`) or a path to a file. A file is sent
to the worker once, named by its SHA-1, and cached there; later jobs for the same program
send only the hash.

### Checkpoints and migration

A job can save its progress: the worker gives it a folder (`$OSN_CHECKPOINT_DIR`) and the job
writes its state to `$OSN_CHECKPOINT_DIR/state`, by writing a temporary file and renaming it
over `state` (so a half-written file is never seen). The worker checks the file about twice a
second and sends every new version (at most 64 KB) to the scheduler, which keeps the latest
one per job; `status` shows its number, size and age.

Whenever the job starts again (after `migrate`, a preemption, or its worker dying) the
scheduler sends that checkpoint to the new worker before the job starts, and the job finds it
in the same place. With `migrate` the worker first sends SIGTERM, so the job can save one last
time, and SIGKILL if it is still running 2 seconds later. The job returns to the queue without
losing an attempt and avoids the worker it left, unless no other worker can take it.
`tests/src/counter.c` is a small job that counts and resumes this way.

### Worker

`drain` on a worker's stdin (or Ctrl+C) stops new jobs, lets the running ones finish, then
leaves cleanly.

| Environment variable | Meaning | Default |
|---|---|---|
| `OSN_CACHE_DIR` | where the worker keeps received programs (give each worker on one machine its own) | `cache` |
| `OSN_CACHE_SIZE_MB` | cache size limit; least recently used programs are evicted | `512` |

## Repository layout

```
Makefile
infra/                  code shared by all three programs
  include/  src/  build/    
apps/
  scheduler/  include/  src/  build/
  worker/     include/  src/  build/
  client/     include/  src/  build/
tests/
  unit/                 unit tests
  scripts/              shell scenarios (one per feature), plus
                          sample.sh  replay of sample_test/TEST.md (needs the course's sample_test/ folder)
                          robust.py  fuzzing, limits, stress (python3, sanitizer build recommended)
                          soak.sh    long-run stability check
  bin/                  binary files
.github/                PR template
```

## Team workflow

1. Never push to `main`. One branch per task, named like `a/scheduler-fifo`.
2. For every task: issue, branch from main (`git pull --rebase origin main first`), PR with the template, one reviewer who runs it on their own machine, merge, close the issue.
3. Author and reviewer both run make clean && make CFLAGS_EXTRA=-Werror && make test on their own machines, then repeat once with make clean && make SAN=1 test. Paste both results into the PR.