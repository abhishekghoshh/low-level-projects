# allocator — Custom C memory allocator (arena + thread-local heap)
#
# Standard layout (mirrors ../huffzip and ../http11_server):
#   src/main.c            Entry point / WIRING ONLY (argv dispatch)
#   src/core/             Generic allocator engine (reusable, domain-free):
#                           arena.c        bump arena over mmap / user buffer
#                           heap_registry.c global registries + thread heaps
#                           heap_slab.c     mmap slabs, split/coalesce, ranges
#                           heap_guard.c    magic/canary/ABA guards, drain
#                           heap_alloc.c    mem_malloc/calloc + stats APIs
#                           heap_free.c     mem_free/realloc/canary-check APIs
#   src/business/         Demo workloads (domain policy over the core):
#                           demo.{h,c}     arena / heap / threads demos
#   include/              Public core header (allocator.h)
#   tests/                Unit tests + verification suites + stress harness
#   build/                Objects + binaries (gitignored)
#
# No external libraries beyond POSIX + pthread (-pthread). macOS needs
# -D_DARWIN_C_SOURCE for MAP_ANON (see alloc_internal.h); the define is
# inert on Linux. Release builds may compile debug guards out with
# -DALLOC_DEBUG=0 (no canaries/poison; cheaper, see docs/10-known-issues.md).
#
# Diagnostic builds (see docs/08-memory-and-performance-diagnostics.md):
#   make san        -> build/allocator_san    (ASan+UBSan, memory/UB/leaks)
#   make vg         -> build/allocator_vg     (clean, for Valgrind/leaks)
#   make perf-bin   -> build/allocator_perf   (release speed + symbols)
#   make tsan       -> build/test_threads_tsan (ThreadSanitizer race audit)
#   make stress-san -> ASan/UBSan stress+corruption harness (tests/stress_san.sh)
# NEVER run Valgrind/perf on the sanitizer binary.

CC      ?= gcc
# _DARWIN_C_SOURCE: harmless on Linux; on macOS exposes MAP_ANON and friends.
FEAT    ?= -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE
CFLAGS  ?= -std=c23 -O2 -Wall -Wextra -Wpedantic $(FEAT) -pthread -Iinclude -Isrc -Isrc/core -Isrc/business

SRC_DIR  = src
CORE_DIR = src/core
BIZ_DIR  = src/business
INC_DIR  = include
BLD_DIR  = build
TST_DIR  = tests

TARGET  = $(BLD_DIR)/allocator
SRCS    = $(SRC_DIR)/main.c $(CORE_DIR)/arena.c $(CORE_DIR)/heap_registry.c \
          $(CORE_DIR)/heap_slab.c $(CORE_DIR)/heap_guard.c \
          $(CORE_DIR)/heap_alloc.c $(CORE_DIR)/heap_free.c \
          $(BIZ_DIR)/demo.c
HDRS    = $(INC_DIR)/allocator.h $(CORE_DIR)/alloc_internal.h $(BIZ_DIR)/demo.h
OBJS    = $(BLD_DIR)/main.o $(BLD_DIR)/core/arena.o $(BLD_DIR)/core/heap_registry.o \
          $(BLD_DIR)/core/heap_slab.o $(BLD_DIR)/core/heap_guard.o \
          $(BLD_DIR)/core/heap_alloc.o $(BLD_DIR)/core/heap_free.o \
          $(BLD_DIR)/business/demo.o

# Library objects (everything except main.c) shared by the unit tests, so
# modules stay testable without the entry point (LIB_OBJS parity).
LIB_OBJS = $(filter-out $(BLD_DIR)/main.o,$(OBJS))

UNIT_TESTS = test_arena test_heap test_hardened test_canaries \
             test_quarantine test_aba_generations test_slab_guard
UNIT_BINS  = $(addprefix $(BLD_DIR)/,$(UNIT_TESTS))

# TSan audits the concurrency suite (one binary per test file — each has
# its own main(); own build dir below so sanitizer flags stay isolated).
TSAN_BINS = $(BLD_DIR)/test_hardened_tsan $(BLD_DIR)/test_quarantine_tsan

.PHONY: all clean test test-unit test-full san vg perf-bin stress-san tsan

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@

$(BLD_DIR)/main.o: $(SRC_DIR)/main.c $(HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BLD_DIR)/core/%.o: $(CORE_DIR)/%.c $(HDRS) | $(BLD_DIR)/core
	$(CC) $(CFLAGS) -c $< -o $@

$(BLD_DIR)/business/%.o: $(BIZ_DIR)/%.c $(HDRS) | $(BLD_DIR)/business
	$(CC) $(CFLAGS) -c $< -o $@

$(BLD_DIR) $(BLD_DIR)/core $(BLD_DIR)/business:
	mkdir -p $@

clean:
	rm -rf $(BLD_DIR)
	rm -f allocator

# Quick smoke: build works + every demo runs clean (full checks are
# test-unit / test-full).
test: $(TARGET)
	./$(TARGET)
	@test -x $(TARGET) && echo "build OK: $(TARGET)"

# C unit tests: one binary per concern under tests/, linked against the
# library objects above (main.c excluded). Run: make test-unit
$(BLD_DIR)/test_%: $(TST_DIR)/test_%.c $(LIB_OBJS) $(HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) $< $(LIB_OBJS) -o $@

test-unit: $(UNIT_BINS)
	@for t in $(UNIT_BINS); do echo "--- $$t ---"; ./$$t || exit 1; done
	@echo "ALL UNIT TESTS PASSED!"

# Full integration suite driving the real binary end to end.
test-full: $(TARGET)
	bash $(TST_DIR)/test_allocator.sh

# --- Diagnostic builds ---------------------------------------------------------
# Three separate binaries, each in its OWN object dir so sanitizer flags can
# never leak into the Valgrind/perf objects. Never run Valgrind or perf on
# allocator_san, and never build allocator_vg/allocator_perf with -fsanitize.
SAN_DIR  = $(BLD_DIR)/san
VG_DIR   = $(BLD_DIR)/vg
PERF_DIR = $(BLD_DIR)/perf

SAN_OBJS  = $(SAN_DIR)/main.o $(SAN_DIR)/core/arena.o $(SAN_DIR)/core/heap_registry.o \
            $(SAN_DIR)/core/heap_slab.o $(SAN_DIR)/core/heap_guard.o \
            $(SAN_DIR)/core/heap_alloc.o $(SAN_DIR)/core/heap_free.o \
            $(SAN_DIR)/business/demo.o
VG_OBJS   = $(VG_DIR)/main.o $(VG_DIR)/core/arena.o $(VG_DIR)/core/heap_registry.o \
            $(VG_DIR)/core/heap_slab.o $(VG_DIR)/core/heap_guard.o \
            $(VG_DIR)/core/heap_alloc.o $(VG_DIR)/core/heap_free.o \
            $(VG_DIR)/business/demo.o
PERF_OBJS = $(PERF_DIR)/main.o $(PERF_DIR)/core/arena.o $(PERF_DIR)/core/heap_registry.o \
            $(PERF_DIR)/core/heap_slab.o $(PERF_DIR)/core/heap_guard.o \
            $(PERF_DIR)/core/heap_alloc.o $(PERF_DIR)/core/heap_free.o \
            $(PERF_DIR)/business/demo.o

SAN_CFLAGS  = -std=c23 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Wpedantic $(FEAT) -pthread -Iinclude -Isrc -Isrc/core -Isrc/business
VG_CFLAGS   = -std=c23 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -Wpedantic $(FEAT) -pthread -Iinclude -Isrc -Isrc/core -Isrc/business
PERF_CFLAGS = -std=c23 -O2 -g -fno-omit-frame-pointer -Wall -Wextra -Wpedantic $(FEAT) -pthread -Iinclude -Isrc -Isrc/core -Isrc/business

san: $(BLD_DIR)/allocator_san
vg: $(BLD_DIR)/allocator_vg
perf-bin: $(BLD_DIR)/allocator_perf

$(BLD_DIR)/allocator_san: $(SAN_OBJS)
	$(CC) $(SAN_CFLAGS) $(SAN_OBJS) -o $@

$(BLD_DIR)/allocator_vg: $(VG_OBJS)
	$(CC) $(VG_CFLAGS) $(VG_OBJS) -o $@

$(BLD_DIR)/allocator_perf: $(PERF_OBJS)
	$(CC) $(PERF_CFLAGS) $(PERF_OBJS) -o $@

$(SAN_DIR)/main.o: $(SRC_DIR)/main.c $(HDRS) | $(SAN_DIR)
	$(CC) $(SAN_CFLAGS) -c $< -o $@

$(SAN_DIR)/core/%.o: $(CORE_DIR)/%.c $(HDRS) | $(SAN_DIR)/core
	$(CC) $(SAN_CFLAGS) -c $< -o $@

$(SAN_DIR)/business/%.o: $(BIZ_DIR)/%.c $(HDRS) | $(SAN_DIR)/business
	$(CC) $(SAN_CFLAGS) -c $< -o $@

$(VG_DIR)/main.o: $(SRC_DIR)/main.c $(HDRS) | $(VG_DIR)
	$(CC) $(VG_CFLAGS) -c $< -o $@

$(VG_DIR)/core/%.o: $(CORE_DIR)/%.c $(HDRS) | $(VG_DIR)/core
	$(CC) $(VG_CFLAGS) -c $< -o $@

$(VG_DIR)/business/%.o: $(BIZ_DIR)/%.c $(HDRS) | $(VG_DIR)/business
	$(CC) $(VG_CFLAGS) -c $< -o $@

$(PERF_DIR)/main.o: $(SRC_DIR)/main.c $(HDRS) | $(PERF_DIR)
	$(CC) $(PERF_CFLAGS) -c $< -o $@

$(PERF_DIR)/core/%.o: $(CORE_DIR)/%.c $(HDRS) | $(PERF_DIR)/core
	$(CC) $(PERF_CFLAGS) -c $< -o $@

$(PERF_DIR)/business/%.o: $(BIZ_DIR)/%.c $(HDRS) | $(PERF_DIR)/business
	$(CC) $(PERF_CFLAGS) -c $< -o $@

# NOTE: one rule per directory, deliberately NOT a combined multi-target
# rule: Apple ships GNU make 3.81, where a multi-target rule's recipe runs
# only for the first needed target and marks the rest "made" without
# creating them (build/vg/core compile then fails). Per-directory rules
# with order-only parents are portable across make 3.81+ and modern make.
$(SAN_DIR):
	mkdir -p $@
$(SAN_DIR)/core: | $(SAN_DIR)
	mkdir -p $@
$(SAN_DIR)/business: | $(SAN_DIR)
	mkdir -p $@
$(VG_DIR):
	mkdir -p $@
$(VG_DIR)/core: | $(VG_DIR)
	mkdir -p $@
$(VG_DIR)/business: | $(VG_DIR)
	mkdir -p $@
$(PERF_DIR):
	mkdir -p $@
$(PERF_DIR)/core: | $(PERF_DIR)
	mkdir -p $@
$(PERF_DIR)/business: | $(PERF_DIR)
	mkdir -p $@

# ASan/UBSan stress+corruption harness; distinct exit codes 42/43 let it
# tell clean rejections (exit 1) apart from sanitizer aborts.
stress-san: $(BLD_DIR)/allocator_san
	bash $(TST_DIR)/stress_san.sh

# --- ThreadSanitizer race audit ------------------------------------------------
# Separate TSan-instrumented binary built from the concurrency-focused
# tests (hardened multi-thread + quarantine hand-offs). Kept apart from
# the ASan binary: sanitizers never share objects. Same CI halt options
# as the http11_server tsan target.
TSAN_DIR    = $(BLD_DIR)/tsan
TSAN_CFLAGS = -std=c23 -O1 -g -fsanitize=thread -fno-omit-frame-pointer -Wall -Wextra -Wpedantic $(FEAT) -pthread -Iinclude -Isrc -Isrc/core -Isrc/business
TSAN_OPTIONS_CI ?= halt_on_error=1:second_deadlock_stack=1

TSAN_LIB_OBJS = $(TSAN_DIR)/core/arena.o $(TSAN_DIR)/core/heap_registry.o \
                $(TSAN_DIR)/core/heap_slab.o $(TSAN_DIR)/core/heap_guard.o \
                $(TSAN_DIR)/core/heap_alloc.o $(TSAN_DIR)/core/heap_free.o \
                $(TSAN_DIR)/business/demo.o

tsan: $(TSAN_BINS)
	TSAN_OPTIONS="$(TSAN_OPTIONS_CI)" ./$(BLD_DIR)/test_hardened_tsan
	TSAN_OPTIONS="$(TSAN_OPTIONS_CI)" ./$(BLD_DIR)/test_quarantine_tsan

$(BLD_DIR)/test_hardened_tsan: $(TST_DIR)/test_hardened.c $(TSAN_LIB_OBJS) $(HDRS) | $(TSAN_DIR)
	$(CC) $(TSAN_CFLAGS) $(TST_DIR)/test_hardened.c $(TSAN_LIB_OBJS) -o $@ -fsanitize=thread

$(BLD_DIR)/test_quarantine_tsan: $(TST_DIR)/test_quarantine.c $(TSAN_LIB_OBJS) $(HDRS) | $(TSAN_DIR)
	$(CC) $(TSAN_CFLAGS) $(TST_DIR)/test_quarantine.c $(TSAN_LIB_OBJS) -o $@ -fsanitize=thread

$(TSAN_DIR)/core/%.o: $(CORE_DIR)/%.c $(HDRS) | $(TSAN_DIR)/core
	$(CC) $(TSAN_CFLAGS) -c $< -o $@

$(TSAN_DIR)/business/%.o: $(BIZ_DIR)/%.c $(HDRS) | $(TSAN_DIR)/business
	$(CC) $(TSAN_CFLAGS) -c $< -o $@

$(TSAN_DIR):
	mkdir -p $@
$(TSAN_DIR)/core: | $(TSAN_DIR)
	mkdir -p $@
$(TSAN_DIR)/business: | $(TSAN_DIR)
	mkdir -p $@
