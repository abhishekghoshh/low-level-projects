# http11_server — HTTP/1.1 REST todo server (C23, POSIX sockets + SQLite)
#
# Standard layout (mirrors ../huffzip, with a business segment):
#   src/main.c            Entry point / WIRING ONLY (signals, registration, run)
#   src/core/             Generic framework (reusable, domain-free):
#                           http.c (wire)  rest.c (routing/interceptors/negotiation)
#                           json.c (JSON AST parser)
#   src/business/         Todo domain logic:
#                           db.{h,c} (SQLite store)  todo_handlers.c (CRUD handlers)
#                           interceptors.{h,c} (logging, negotiation, headers)
#   include/              Public core headers (http.h, rest.h)
#   public/               Static assets served to clients
#   tests/                Unit tests + verification suite + stress harness
#   build/                Objects + binary (gitignored)
#
# Diagnostic builds (see README §6 / AGENTS.md §9.4 — never Valgrind/perf _san):
#   make san        -> build/server_san    (ASan+UBSan)
#   make vg         -> build/server_vg     (clean, for Valgrind/leaks)
#   make perf-bin   -> build/server_perf   (release speed + symbols)
#   make stress-san -> ASan/UBSan stress+corruption harness (tests/stress_san.sh)

CC      ?= gcc
CFLAGS  ?= -std=c23 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Isrc/core -Isrc/business

SRC_DIR  = src
CORE_DIR = src/core
BIZ_DIR  = src/business
INC_DIR  = include
BLD_DIR  = build
TST_DIR  = tests

TARGET  = $(BLD_DIR)/server
SRCS    = $(SRC_DIR)/main.c $(CORE_DIR)/http.c $(CORE_DIR)/rest.c \
          $(CORE_DIR)/json.c $(CORE_DIR)/lru_cache.c $(BIZ_DIR)/db.c \
          $(BIZ_DIR)/todo_handlers.c $(BIZ_DIR)/interceptors.c
HDRS    = $(INC_DIR)/http.h $(INC_DIR)/rest.h $(INC_DIR)/lru_cache.h \
          $(CORE_DIR)/json.h $(BIZ_DIR)/db.h $(BIZ_DIR)/todo_handlers.h \
          $(BIZ_DIR)/interceptors.h
OBJS    = $(BLD_DIR)/main.o $(BLD_DIR)/core/http.o $(BLD_DIR)/core/rest.o \
          $(BLD_DIR)/core/json.o $(BLD_DIR)/core/lru_cache.o \
          $(BLD_DIR)/business/db.o $(BLD_DIR)/business/todo_handlers.o \
          $(BLD_DIR)/business/interceptors.o

# Library objects (everything except main.c) shared by the unit tests.
LIB_OBJS = $(filter-out $(BLD_DIR)/main.o,$(OBJS))
UNIT_TESTS = test_http test_rest test_json test_db test_lru test_integration
UNIT_BINS  = $(addprefix $(BLD_DIR)/,$(UNIT_TESTS))

LDFLAGS ?= -lsqlite3 -lpthread

.PHONY: all clean run test test-unit test-full san vg perf-bin stress-san test-drain tsan test-queue

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ $(LDFLAGS)

$(BLD_DIR)/main.o: $(SRC_DIR)/main.c $(HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BLD_DIR)/core/%.o: $(CORE_DIR)/%.c $(HDRS) | $(BLD_DIR)/core
	$(CC) $(CFLAGS) -c $< -o $@

$(BLD_DIR)/business/%.o: $(BIZ_DIR)/%.c $(HDRS) | $(BLD_DIR)/business
	$(CC) $(CFLAGS) -c $< -o $@

$(BLD_DIR) $(BLD_DIR)/core $(BLD_DIR)/business:
	mkdir -p $@

run: $(TARGET)
	./$(TARGET)

clean:
	rm -rf $(BLD_DIR)
	rm -f server todos.db todos.db-wal todos.db-shm src/*.o src/core/*.o src/business/*.o

# Quick smoke: binary exists and starts (full checks are test-unit/test-full).
test: $(TARGET)
	@test -x $(TARGET) && echo "build OK: $(TARGET)"

# C unit tests: one binary per module, linked against the library
# objects (main.c excluded). Run: make test-unit
$(BLD_DIR)/test_%: $(TST_DIR)/test_%.c $(LIB_OBJS) $(HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) $< $(LIB_OBJS) -o $@ $(LDFLAGS)

test-unit: $(TARGET) $(UNIT_BINS)
	@for t in $(UNIT_BINS); do echo "--- $$t ---"; ./$$t || exit 1; done
	@echo "ALL UNIT TESTS PASSED!"

# Full integration suite driving the real binary on real HTTP traffic.
test-full: $(TARGET)
	bash $(TST_DIR)/test_http11_server.sh

# --- Diagnostic builds (README §6) ---------------------------------------------
# Three separate binaries, each in its OWN object dir so sanitizer flags can
# never leak into the Valgrind/perf objects. Never run Valgrind or perf on
# server_san, and never build server_vg/server_perf with -fsanitize.
SAN_DIR  = $(BLD_DIR)/san
VG_DIR   = $(BLD_DIR)/vg
PERF_DIR = $(BLD_DIR)/perf

SAN_OBJS  = $(SAN_DIR)/main.o $(SAN_DIR)/core/http.o $(SAN_DIR)/core/rest.o \
            $(SAN_DIR)/core/json.o $(SAN_DIR)/core/lru_cache.o \
            $(SAN_DIR)/business/db.o $(SAN_DIR)/business/todo_handlers.o \
            $(SAN_DIR)/business/interceptors.o
VG_OBJS   = $(VG_DIR)/main.o $(VG_DIR)/core/http.o $(VG_DIR)/core/rest.o \
            $(VG_DIR)/core/json.o $(VG_DIR)/core/lru_cache.o \
            $(VG_DIR)/business/db.o $(VG_DIR)/business/todo_handlers.o \
            $(VG_DIR)/business/interceptors.o
PERF_OBJS = $(PERF_DIR)/main.o $(PERF_DIR)/core/http.o $(PERF_DIR)/core/rest.o \
            $(PERF_DIR)/core/json.o $(PERF_DIR)/core/lru_cache.o \
            $(PERF_DIR)/business/db.o $(PERF_DIR)/business/todo_handlers.o \
            $(PERF_DIR)/business/interceptors.o

SAN_CFLAGS  = -std=c23 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Isrc/core -Isrc/business
VG_CFLAGS   = -std=c23 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Isrc/core -Isrc/business
PERF_CFLAGS = -std=c23 -O2 -g -fno-omit-frame-pointer -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Isrc/core -Isrc/business

san: $(BLD_DIR)/server_san
vg: $(BLD_DIR)/server_vg
perf-bin: $(BLD_DIR)/server_perf

$(BLD_DIR)/server_san: $(SAN_OBJS)
	$(CC) $(SAN_CFLAGS) $(SAN_OBJS) -o $@ $(LDFLAGS)

$(BLD_DIR)/server_vg: $(VG_OBJS)
	$(CC) $(VG_CFLAGS) $(VG_OBJS) -o $@ $(LDFLAGS)

$(BLD_DIR)/server_perf: $(PERF_OBJS)
	$(CC) $(PERF_CFLAGS) $(PERF_OBJS) -o $@ $(LDFLAGS)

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

$(SAN_DIR) $(VG_DIR) $(PERF_DIR) $(SAN_DIR)/core $(VG_DIR)/core $(PERF_DIR)/core \
$(SAN_DIR)/business $(VG_DIR)/business $(PERF_DIR)/business:
	mkdir -p $@

# ASan/UBSan stress + corruption harness; distinct exit codes 42/43 let it
# tell clean rejections (exit 1) apart from sanitizer aborts (see README §6).
stress-san: $(BLD_DIR)/server_san
	bash $(TST_DIR)/stress_san.sh

QUEUE_BIN = $(BLD_DIR)/test_route_queue_timeout

# --- Drain registry harness (ASan + TSan; isolated flags) -------------------
# test_http_drain links LIB_OBJS (incl. http.c) only — sanitizers stay scoped
# to these binaries and never touch the server build above.
DRAIN_BIN      = $(BLD_DIR)/test_http_drain
DRAIN_TSAN_BIN = $(BLD_DIR)/test_http_drain_tsan
DRAIN_SAN_CFLAGS  = -std=c23 -O2 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Isrc/core -Isrc/business
DRAIN_TSAN_CFLAGS = -std=c23 -O1 -g -fsanitize=thread -fno-omit-frame-pointer -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Isrc/core -Isrc/business
TSAN_OPTIONS_CI ?= halt_on_error=1:second_deadlock_stack=1

test-drain: $(DRAIN_BIN)
	./$(DRAIN_BIN)

$(DRAIN_BIN): $(TST_DIR)/test_http_drain.c $(LIB_OBJS) $(HDRS) | $(BLD_DIR)
	$(CC) $(DRAIN_SAN_CFLAGS) $(TST_DIR)/test_http_drain.c $(LIB_OBJS) -o $@ -fsanitize=address,undefined $(LDFLAGS)

tsan: $(DRAIN_TSAN_BIN) $(QUEUE_BIN)_tsan
	TSAN_OPTIONS="$(TSAN_OPTIONS_CI)" ./$(DRAIN_TSAN_BIN)
	TSAN_OPTIONS="$(TSAN_OPTIONS_CI)" ./$(QUEUE_BIN)_tsan

$(DRAIN_TSAN_BIN): $(TST_DIR)/test_http_drain.c $(LIB_OBJS) $(HDRS) | $(BLD_DIR)
	$(CC) $(DRAIN_TSAN_CFLAGS) $(TST_DIR)/test_http_drain.c $(LIB_OBJS) -o $@ -fsanitize=thread $(LDFLAGS)

$(QUEUE_BIN)_tsan: $(TST_DIR)/test_route_queue_timeout.c $(LIB_OBJS) $(HDRS) | $(BLD_DIR)
	$(CC) $(DRAIN_TSAN_CFLAGS) $(TST_DIR)/test_route_queue_timeout.c $(LIB_OBJS) -o $@ -fsanitize=thread $(LDFLAGS)

# Per-route queue-wait harness (ASan; same isolated-flags pattern as drain).
test-queue: $(QUEUE_BIN)
	./$(QUEUE_BIN)

$(QUEUE_BIN): $(TST_DIR)/test_route_queue_timeout.c $(LIB_OBJS) $(HDRS) | $(BLD_DIR)
	$(CC) $(DRAIN_SAN_CFLAGS) $(TST_DIR)/test_route_queue_timeout.c $(LIB_OBJS) -o $@ -fsanitize=address,undefined $(LDFLAGS)
