# raft — C23 Raft consensus engine (library + verification suite)
#
# Standard layout (workspace section 9):
#   include/raft/raft.h  Public contract: RPC structs, raft_env_t hooks, API
#   src/                 raft_core.c (state machine), raft_log.c (log+compaction),
#                        raft_membership.c (joint-consensus quorums),
#                        raft_internal.h (shared private state)
#   tests/               test_raft.c — unit checks + deterministic multi-node sim
#   build/               Objects + test binary (gitignored)
#
# This is a library project: there is no server binary. `make` builds the
# static library and the test binary; `make test` runs the full suite.
# CMakeLists.txt is kept as a secondary build path (see docs/05).
#
# Diagnostic builds (see docs/07):
#   make san        -> build/raft_san   (ASan+UBSan, memory/UB/leaks)
#   make vg         -> build/raft_vg    (clean, for Valgrind/leaks)
#   make perf-bin   -> build/raft_perf  (release speed + symbols, for perf)
#   make stress-san -> ASan/UBSan run of the sim suite (tests/stress_san.sh)
# NEVER run Valgrind/perf on the sanitizer binary.

CC      ?= cc
CFLAGS  ?= -O2
WARN    := -std=c23 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -Wsign-conversion -Wstrict-prototypes -Wnull-dereference
INCLUDES := -Iinclude

SRC_DIR = src
INC_DIR = include
BLD_DIR = build
TST_DIR = tests

LIB_SRCS = $(SRC_DIR)/raft_core.c $(SRC_DIR)/raft_log.c $(SRC_DIR)/raft_membership.c
LIB_HDRS = $(INC_DIR)/raft/raft.h $(SRC_DIR)/raft_internal.h
LIB_OBJS = $(patsubst $(SRC_DIR)/%.c,$(BLD_DIR)/%.o,$(LIB_SRCS))
LIB      = $(BLD_DIR)/libraft.a
TEST_BIN = $(BLD_DIR)/test_raft

.PHONY: all clean test test-unit test-full san vg perf-bin stress-san

all: $(LIB) $(TEST_BIN)

$(LIB): $(LIB_OBJS)
	$(AR) rcs $@ $(LIB_OBJS)

$(TEST_BIN): $(TST_DIR)/test_raft.c $(LIB) $(LIB_HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) $(TST_DIR)/test_raft.c $(LIB) -o $@

$(BLD_DIR)/%.o: $(SRC_DIR)/%.c $(LIB_HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) -c $< -o $@

$(BLD_DIR):
	mkdir -p $(BLD_DIR)

clean:
	rm -rf $(BLD_DIR)

# The suite is one binary; test/test-unit/test-full all run it (unit checks
# first, then the deterministic multi-node simulations).
test: $(TEST_BIN)
	./$(TEST_BIN)

test-unit: $(TEST_BIN)
	./$(TEST_BIN)

test-full: $(TEST_BIN)
	./$(TEST_BIN)

# --- Diagnostic builds (workspace section 9.4: never mix variants) ------------------
SAN_DIR  = $(BLD_DIR)/san
VG_DIR   = $(BLD_DIR)/vg
PERF_DIR = $(BLD_DIR)/perf

SAN_OBJS  = $(patsubst $(SRC_DIR)/%.c,$(SAN_DIR)/%.o,$(LIB_SRCS))
VG_OBJS   = $(patsubst $(SRC_DIR)/%.c,$(VG_DIR)/%.o,$(LIB_SRCS))
PERF_OBJS = $(patsubst $(SRC_DIR)/%.c,$(PERF_DIR)/%.o,$(LIB_SRCS))

san: $(BLD_DIR)/test_raft_san
vg: $(BLD_DIR)/test_raft_vg
perf-bin: $(BLD_DIR)/test_raft_perf

$(BLD_DIR)/test_raft_san: $(SAN_DIR)/test_raft.o $(SAN_OBJS) | $(BLD_DIR)
	$(CC) $(SAN_CFLAGS) $(SAN_DIR)/test_raft.o $(SAN_OBJS) -o $@

$(BLD_DIR)/test_raft_vg: $(VG_DIR)/test_raft.o $(VG_OBJS) | $(BLD_DIR)
	$(CC) $(VG_CFLAGS) $(VG_DIR)/test_raft.o $(VG_OBJS) -o $@

$(BLD_DIR)/test_raft_perf: $(PERF_DIR)/test_raft.o $(PERF_OBJS) | $(BLD_DIR)
	$(CC) $(PERF_CFLAGS) $(PERF_DIR)/test_raft.o $(PERF_OBJS) -o $@

SAN_CFLAGS  := -std=c23 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -Wsign-conversion -Wstrict-prototypes -Wnull-dereference $(INCLUDES)
VG_CFLAGS   := -std=c23 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -Wsign-conversion -Wstrict-prototypes -Wnull-dereference $(INCLUDES)
PERF_CFLAGS := -std=c23 -O2 -g -fno-omit-frame-pointer -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -Wsign-conversion -Wstrict-prototypes -Wnull-dereference $(INCLUDES)

$(SAN_DIR)/test_raft.o: $(TST_DIR)/test_raft.c $(LIB_HDRS) | $(SAN_DIR)
	$(CC) $(SAN_CFLAGS) -c $< -o $@
$(VG_DIR)/test_raft.o: $(TST_DIR)/test_raft.c $(LIB_HDRS) | $(VG_DIR)
	$(CC) $(VG_CFLAGS) -c $< -o $@
$(PERF_DIR)/test_raft.o: $(TST_DIR)/test_raft.c $(LIB_HDRS) | $(PERF_DIR)
	$(CC) $(PERF_CFLAGS) -c $< -o $@

$(SAN_DIR)/%.o: $(SRC_DIR)/%.c $(LIB_HDRS) | $(SAN_DIR)
	$(CC) $(SAN_CFLAGS) -c $< -o $@
$(VG_DIR)/%.o: $(SRC_DIR)/%.c $(LIB_HDRS) | $(VG_DIR)
	$(CC) $(VG_CFLAGS) -c $< -o $@
$(PERF_DIR)/%.o: $(SRC_DIR)/%.c $(LIB_HDRS) | $(PERF_DIR)
	$(CC) $(PERF_CFLAGS) -c $< -o $@

$(SAN_DIR) $(VG_DIR) $(PERF_DIR):
	mkdir -p $@

# ASan/UBSan harness over the sim suite; distinct exit codes (42 ASan,
# 43 UBSan, signal = crash) distinguish clean assertion failures (1) from
# sanitizer reports in tests/stress_san.sh.
stress-san: $(BLD_DIR)/test_raft_san
	bash $(TST_DIR)/stress_san.sh
