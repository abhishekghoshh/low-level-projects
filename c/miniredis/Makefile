# miniredis — Makefile (workspace standard: objects/binaries under build/)
#
# Backend selection by UNAME_S (blueprint-compatible):
#   Linux        -> src/net/ae_epoll.c
#   Darwin/BSD   -> src/net/ae_kqueue.c
# Pattern rule: build/%.o from src/%.c (mirrors the src tree, so no .o
# ever lands in src/). `make` alone must work on macOS-clang.

CC      ?= cc
UNAME_S := $(shell uname -s)

CFLAGS  ?= -O2 -g
WARN    := -std=c23 -O2 -Wall -Wextra -Wpedantic -D_POSIX_C_SOURCE=200809L
INCLUDES := -Isrc
LDFLAGS += -lpthread -lm

ifeq ($(UNAME_S),Linux)
  AE_SRC := src/net/ae_epoll.c
else
  AE_SRC := src/net/ae_kqueue.c
endif

SRCS := src/main.c \
        src/config.c \
        src/resp/resp.c \
        src/cmd/commands.c \
        src/ds/sds.c src/ds/dict.c src/ds/skiplist.c \
        src/mem/mem.c \
        src/evict/evict.c \
        src/expire/expire.c \
        src/bio/bio.c \
        src/persist/rdb.c src/persist/rdb_scheduler.c src/persist/aof.c src/persist/aof_rewrite.c \
        src/stats/stats.c \
        src/web/http_api.c \
        $(AE_SRC)

BUILD  := build
OBJDIR := $(BUILD)/obj
OBJS   := $(patsubst src/%.c,$(OBJDIR)/%.o,$(SRCS))
TARGET := $(BUILD)/miniredis-server

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) -o $@ $(OBJS) $(LDFLAGS)

$(OBJDIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) -c $< -o $@

# Unit tests link every library object except main.o (workspace LIB_OBJS
# parity), so modules stay testable without the entry point.
LIB_OBJS := $(filter-out $(OBJDIR)/main.o,$(OBJS))

$(BUILD)/test_ds: tests/test_ds.c $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) -o $@ tests/test_ds.c $(LIB_OBJS) $(LDFLAGS)

clean:
	rm -rf $(BUILD)

.PHONY: all clean test test-unit test-full san vg perf-bin

test-unit: $(BUILD)/test_ds
	./$(BUILD)/test_ds

test: $(TARGET)
	bash tests/smoke_test.sh

test-full: test

# Diagnostic variants (workspace §9.4: never mix sanitizers with vg/perf)
san: CFLAGS = -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
san: clean $(TARGET)
	@echo "san build: $(TARGET)"

vg: CFLAGS = -O1 -g -fno-omit-frame-pointer
vg: clean $(TARGET)
	@echo "vg build: $(TARGET)"

perf-bin: CFLAGS = -O2 -g
perf-bin: clean $(TARGET)
	@echo "perf build: $(TARGET)"
