# Usage:
#   make                    build scheduler, worker, client
#   make scheduler          build only the scheduler (also: worker, client)
#   make tests              build job programs tests/src/*.c into tests/bin/
#   make unit               build unit tests tests/unit/*.c into tests/bin/unit/
#   make test               build all, run unit tests
#   make test-integration   run tests/scripts/integration.sh (may need sudo; local only)
#   make SAN=1              build with sanitizers (make clean first)
#   make CC=clang           build with a different compiler
#   make clean
#   make tools              build stubs tests/tools/*.c into tests/bin/tools/

# Compiler: override with "make CC=clang" or "CC=clang make".
# Make predefines CC as "cc", so "CC ?= gcc" would never take effect;
# check the variable's origin instead. Only the built-in default is replaced.
ifeq ($(origin CC),default)
  CC := gcc
endif

# -Werror is NOT on by default so a stray warning does not block local work.
# CI passes CFLAGS_EXTRA=-Werror.
CFLAGS   := -std=gnu11 -Wall -Wextra -g -pthread -MMD -MP
LDFLAGS  := -pthread
LDLIBS   :=

# Extra flags from the command line or CI, e.g.  make CFLAGS_EXTRA=-Werror
CFLAGS += $(CFLAGS_EXTRA)

# make SAN=1 : AddressSanitizer + UBSan for scheduler/worker/client and the
# unit tests. Run "make clean" first (make does not notice flag changes).
# Job programs in tests/src/ are deliberately NOT sanitized: ASan reserves a
# huge address space and would trip the worker's RLIMIT_AS on jobs.
ifeq ($(SAN),1)
  CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer
  LDFLAGS += -fsanitize=address,undefined
  # UBSan only prints by default; make it fail the run.
  UBSAN_OPTIONS ?= halt_on_error=1:print_stacktrace=1
  export UBSAN_OPTIONS
endif

# Header search paths per component.
INFRA_INC     := -Iinfra/include
SCHEDULER_INC := $(INFRA_INC) -Iapps/scheduler/include
WORKER_INC    := $(INFRA_INC) -Iapps/worker/include
CLIENT_INC    := $(INFRA_INC) -Iapps/client/include

# Sources and objects
INFRA_SRC     := $(wildcard infra/src/*.c)
SCHEDULER_SRC := $(wildcard apps/scheduler/src/*.c)
WORKER_SRC    := $(wildcard apps/worker/src/*.c)
CLIENT_SRC    := $(wildcard apps/client/src/*.c)

INFRA_OBJ     := $(patsubst infra/src/%.c,infra/build/%.o,$(INFRA_SRC))
SCHEDULER_OBJ := $(patsubst apps/scheduler/src/%.c,apps/scheduler/build/%.o,$(SCHEDULER_SRC))
WORKER_OBJ    := $(patsubst apps/worker/src/%.c,apps/worker/build/%.o,$(WORKER_SRC))
CLIENT_OBJ    := $(patsubst apps/client/src/%.c,apps/client/build/%.o,$(CLIENT_SRC))

# Everything in the scheduler except main.c, so unit tests can link the
# scheduler's logic (state machine, scheduling pass) without a second main().
# Keep main() alone in apps/scheduler/src/main.c for this to work.
SCHEDULER_LIB_OBJ := $(filter-out %/main.o,$(SCHEDULER_OBJ))

# The same for the client, so its command parsing can be unit tested too.
CLIENT_LIB_OBJ := $(filter-out %/main.o,$(CLIENT_OBJ))

# ...and the worker (its cache, for one).
WORKER_LIB_OBJ := $(filter-out %/main.o,$(WORKER_OBJ))

# Job programs (run BY the worker): tests/src/foo.c -> tests/bin/foo
# Standalone, no infra, never sanitized.
TEST_SRC := $(wildcard tests/src/*.c)
TEST_BIN := $(patsubst tests/src/%.c,tests/bin/%,$(TEST_SRC))

# Unit tests (link infra + scheduler logic): tests/unit/foo.c -> tests/bin/unit/foo
UNIT_INC := $(INFRA_INC) -Iapps/scheduler/include -Iapps/client/include -Iapps/worker/include
UNIT_SRC := $(wildcard tests/unit/*.c)
UNIT_BIN := $(patsubst tests/unit/%.c,tests/bin/unit/%,$(UNIT_SRC))

# Helper programs (stub worker, ...): tests/tools/foo.c -> tests/bin/tools/foo
TOOL_SRC := $(wildcard tests/tools/*.c)
TOOL_BIN := $(patsubst tests/tools/%.c,tests/bin/tools/%,$(TOOL_SRC))

.PHONY: all tests unit tools tools test test-integration clean
all: scheduler worker client

# ---- executables (placed at the repo root, as the spec expects) ----
scheduler: $(SCHEDULER_OBJ) $(INFRA_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

worker: $(WORKER_OBJ) $(INFRA_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

client: $(CLIENT_OBJ) $(INFRA_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# ---- object rules (one per component so each gets its own -I flags) ----
infra/build/%.o: infra/src/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(INFRA_INC) -c $< -o $@

apps/scheduler/build/%.o: apps/scheduler/src/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(SCHEDULER_INC) -c $< -o $@

apps/worker/build/%.o: apps/worker/src/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WORKER_INC) -c $< -o $@

apps/client/build/%.o: apps/client/src/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(CLIENT_INC) -c $< -o $@

# ---- job programs ----
tests: $(TEST_BIN)

tests/bin/%: tests/src/%.c
	@mkdir -p $(@D)
	$(CC) -O0 -Wall -Wextra -g -o $@ $< -lm

#---- unit tests ----
unit: $(UNIT_BIN)

# Stub programs for manual testing: tests/tools/foo.c -> tests/bin/tools/foo
TOOLS_INC := $(INFRA_INC)
TOOLS_SRC := $(wildcard tests/tools/*.c)
TOOLS_BIN := $(patsubst tests/tools/%.c,tests/bin/tools/%,$(TOOLS_SRC))

# -MMD/-MP are dropped here: they would write stray .d files next to the binary.
tests/bin/unit/%: tests/unit/%.c $(wildcard tests/unit/*.h) $(INFRA_OBJ) $(SCHEDULER_LIB_OBJ) $(CLIENT_LIB_OBJ) $(WORKER_LIB_OBJ)
	@mkdir -p $(@D)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $(UNIT_INC) -o $@ $< $(INFRA_OBJ) $(SCHEDULER_LIB_OBJ) $(CLIENT_LIB_OBJ) $(WORKER_LIB_OBJ) $(LDFLAGS) $(LDLIBS)
 

#---- helper tools (stub worker) ----
tools: $(TOOL_BIN)

tests/bin/tools/%: tests/tools/%.c $(INFRA_OBJ)
	@mkdir -p $(@D)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $(INFRA_INC) -o $@ $< $(INFRA_OBJ) $(LDFLAGS) $(LDLIBS)

test: unit
	@set -e; for t in $(UNIT_BIN); do echo "== $$t"; ./$$t; done
 
# Run a single unit test:  make run-test_framing
run-%: tests/bin/unit/%
	./$<
 
# End-to-end scenarios: need the real programs and the job programs, and may
# need sudo (privilege dropping, rlimits). Run locally.
test-integration: all tests
	bash tests/scripts/integration.sh
 
clean:
	rm -rf infra/build apps/scheduler/build apps/worker/build apps/client/build tests/bin
	rm -f scheduler worker client
 
# Header dependency tracking (from -MMD -MP): editing any header
# rebuilds every .o that includes it.
-include $(INFRA_OBJ:.o=.d) $(SCHEDULER_OBJ:.o=.d) $(WORKER_OBJ:.o=.d) $(CLIENT_OBJ:.o=.d)

# ---- tool stubs (e.g. stub_scheduler) ----
tools: $(TOOLS_BIN)

# Same -MMD/-MP filtering as the unit rule, so no stray .d files land in tests/bin.
tests/bin/tools/%: tests/tools/%.c $(INFRA_OBJ)
	@mkdir -p $(@D)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $(TOOLS_INC) -o $@ $< $(INFRA_OBJ) $(LDFLAGS) $(LDLIBS)