## What and why

<!-- One or two sentences. Link the issue: Closes #__ -->

**Spec section(s):** <!-- e.g. 4C Heartbeats and fault tolerance -->

## How I tested

- **OS / machine:** <!-- e.g. macOS 15 arm64, Ubuntu 24.04 -->
- **Ran as root (sudo)?** <!-- yes / no. Needed for anything touching job isolation -->
- **Commands or script:** <!-- e.g. make run-test_state, tests/scripts/kill_worker.sh -->
- **Result:** <!-- what you saw. Paste the relevant log lines -->

## Author checklist

- [ ] `git pull --rebase origin main` done, no conflicts
- [ ] `make clean && make CFLAGS_EXTRA=-Werror` builds with no warnings (skip until all three apps compile)
- [ ] `make test` passes
- [ ] `make clean && make SAN=1 test` passes with no ASan/UBSan reports
- [ ] Ran the scenario above myself, on the OS listed
- [ ] New pure logic (state transitions, scheduling pass) has a unit test in `tests/unit/`
- [ ] All output goes through `log_line()`; log and `[Event]` text match the spec
- [ ] Job and worker state changes go through `job_set_state()` / `worker_set_state()`
- [ ] Return values checked (`send`, `recv`, `read`, `write`, `fork`, `waitpid`, `chdir`, `chown`, `setuid`, `setrlimit`, `malloc`)
- [ ] Scheduler loop never blocks: uses `frame_extract()` and the `outq_t`, not `recv_msg()` / `send_all()`
- [ ] No `system()` anywhere; no fixed ports in tests
- [ ] No build output committed (`*.o`, `tests/bin/`, executables)
- [ ] Commits have real messages and my own name; written by me, no agentic AI tool used on this branch
- [ ] **Touches `infra/include/protocol_defs.h`?** Then `docs/protocol.md` is updated in this PR, both ends of the message are updated, and all three of us are tagged

## Reviewer checklist

- [ ] **Reviewer OS:** <!-- different from the author's if possible -->
- [ ] Pulled the branch, ran `make test` and `make clean && make SAN=1 test` on **my** machine
- [ ] Ran the author's scenario on my machine
- [ ] Read the diff against the spec section, not just against the PR description
- [ ] Checked for unbounded buffers, leaked fds (`lsof`), zombie processes (`ps`), missing locks
- [ ] Merging with a merge commit or rebase, **not squash**, so each person's commits survive