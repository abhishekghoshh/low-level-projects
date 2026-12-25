# huffzip — Lossless Huffman compressor with SHA-256 verification
#
# Standard layout:
#   src/       C sources (main.c + one module per concern)
#   include/   Public header (huffzip.h)
#   tests/     Verification suite (tests/test_huffzip.sh)
#   build/     Objects + binary (gitignored)
#
# Diagnostic builds (see README §6 "Memory & Performance Diagnostics"):
#   make san        -> build/huffzip_san   (ASan+UBSan, memory/UB/leaks)
#   make vg         -> build/huffzip_vg    (clean, for Valgrind/leaks)
#   make perf-bin   -> build/huffzip_perf  (release speed + symbols, for perf)
#   make stress-san -> ASan/UBSan stress+corruption harness (tests/stress_san.sh)
# NEVER run Valgrind/perf on the sanitizer binary (see README §6).

CC      = gcc
CFLAGS  = -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude

SRC_DIR = src
INC_DIR = include
BLD_DIR = build
TST_DIR = tests

TARGET  = $(BLD_DIR)/huffzip
SRCS    = $(SRC_DIR)/main.c $(SRC_DIR)/compress.c $(SRC_DIR)/engine.c \
          $(SRC_DIR)/engine_v1.c $(SRC_DIR)/engine_v2.c $(SRC_DIR)/engine_v3.c \
          $(SRC_DIR)/header.c $(SRC_DIR)/bitstream.c $(SRC_DIR)/huffman.c \
          $(SRC_DIR)/sha256.c $(SRC_DIR)/util.c
HDRS    = $(INC_DIR)/huffzip.h
OBJS    = $(patsubst $(SRC_DIR)/%.c,$(BLD_DIR)/%.o,$(SRCS))

# Library objects (everything except main.c) shared by the unit tests.
LIB_OBJS = $(filter-out $(BLD_DIR)/main.o,$(OBJS))
UNIT_TESTS = test_util test_huffman test_bitstream test_header test_engine test_integration
UNIT_BINS  = $(addprefix $(BLD_DIR)/,$(UNIT_TESTS))

# --- OpenSSL detection -------------------------------------------------------
# Prefer pkg-config (works on Linux and on macOS/Homebrew).
# Fall back to the well-known Homebrew prefixes on macOS, then to a bare
# -lcrypto (Linux, where headers/libs live in the default search paths).
PKG_CONFIG := $(shell command -v pkg-config 2>/dev/null)

ifneq ($(PKG_CONFIG),)
OPENSSL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcrypto 2>/dev/null)
OPENSSL_LIBS := $(shell $(PKG_CONFIG) --libs libcrypto 2>/dev/null)
endif

ifeq ($(STRIP),)
ifeq ($(OPENSSL_LIBS),)
ifneq ($(wildcard /opt/homebrew/opt/openssl/include/openssl/crypto.h),)
OPENSSL_PREFIX := /opt/homebrew/opt/openssl
else ifneq ($(wildcard /usr/local/opt/openssl/include/openssl/crypto.h),)
OPENSSL_PREFIX := /usr/local/opt/openssl
endif

ifneq ($(OPENSSL_PREFIX),)
OPENSSL_CFLAGS := -I$(OPENSSL_PREFIX)/include
OPENSSL_LIBS := -L$(OPENSSL_PREFIX)/lib -lcrypto
else
OPENSSL_LIBS := -lcrypto
endif
endif
endif

.PHONY: all clean test test-unit test-full san vg perf-bin stress-san

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ $(OPENSSL_LIBS)

$(BLD_DIR)/%.o: $(SRC_DIR)/%.c $(HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) $(OPENSSL_CFLAGS) -c $< -o $@

$(BLD_DIR):
	mkdir -p $(BLD_DIR)

clean:
	rm -rf $(BLD_DIR)
	rm -f *.huf *.out

test: $(TARGET)
	@printf 'hello huffman hello hello!!\n' > sample.txt
	./$(TARGET) compress sample.txt sample.txt.huf
	./$(TARGET) decompress sample.txt.huf sample.txt.out
	./$(TARGET) verify sample.txt.huf sample.txt.out
	cmp sample.txt sample.txt.out && echo "round-trip OK"
	@rm -f sample.txt sample.txt.huf sample.txt.out

# C unit tests: one binary per module under tests/, linked against the
# library objects above (main.c excluded). Run: make test-unit
$(BLD_DIR)/test_%: $(TST_DIR)/test_%.c $(LIB_OBJS) $(HDRS) | $(BLD_DIR)
	$(CC) $(CFLAGS) $(OPENSSL_CFLAGS) $< $(LIB_OBJS) -o $@ $(OPENSSL_LIBS)

test-unit: $(UNIT_BINS)
	@for t in $(UNIT_BINS); do echo "--- $$t ---"; ./$$t || exit 1; done
	@echo "ALL UNIT TESTS PASSED!"

# Full 8-case edge/corruption suite (tests/test_huffzip.sh)
test-full: $(TARGET)
	bash $(TST_DIR)/test_huffzip.sh

# --- Diagnostic builds (README §6) ---------------------------------------------
# Three separate binaries, each built into its OWN object dir so sanitizer
# flags can never leak into the Valgrind/perf objects. Never run Valgrind or
# perf on huffzip_san, and never build huffzip_vg/huffzip_perf with
# -fsanitize (see README §6 for why).
SAN_DIR  = $(BLD_DIR)/san
VG_DIR   = $(BLD_DIR)/vg
PERF_DIR = $(BLD_DIR)/perf

SAN_OBJS  = $(patsubst $(SRC_DIR)/%.c,$(SAN_DIR)/%.o,$(SRCS))
VG_OBJS   = $(patsubst $(SRC_DIR)/%.c,$(VG_DIR)/%.o,$(SRCS))
PERF_OBJS = $(patsubst $(SRC_DIR)/%.c,$(PERF_DIR)/%.o,$(SRCS))

SAN_CFLAGS  = -std=c23 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Wpedantic -Iinclude
VG_CFLAGS   = -std=c23 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -Wpedantic -Iinclude
PERF_CFLAGS = -std=c23 -O2 -g -fno-omit-frame-pointer -Wall -Wextra -Wpedantic -Iinclude

san: $(BLD_DIR)/huffzip_san
vg: $(BLD_DIR)/huffzip_vg
perf-bin: $(BLD_DIR)/huffzip_perf

$(BLD_DIR)/huffzip_san: $(SAN_OBJS)
	$(CC) $(SAN_CFLAGS) $(SAN_OBJS) -o $@ $(OPENSSL_LIBS)

$(BLD_DIR)/huffzip_vg: $(VG_OBJS)
	$(CC) $(VG_CFLAGS) $(VG_OBJS) -o $@ $(OPENSSL_LIBS)

$(BLD_DIR)/huffzip_perf: $(PERF_OBJS)
	$(CC) $(PERF_CFLAGS) $(PERF_OBJS) -o $@ $(OPENSSL_LIBS)

$(SAN_DIR)/%.o: $(SRC_DIR)/%.c $(HDRS) | $(SAN_DIR)
	$(CC) $(SAN_CFLAGS) $(OPENSSL_CFLAGS) -c $< -o $@

$(VG_DIR)/%.o: $(SRC_DIR)/%.c $(HDRS) | $(VG_DIR)
	$(CC) $(VG_CFLAGS) $(OPENSSL_CFLAGS) -c $< -o $@

$(PERF_DIR)/%.o: $(SRC_DIR)/%.c $(HDRS) | $(PERF_DIR)
	$(CC) $(PERF_CFLAGS) $(OPENSSL_CFLAGS) -c $< -o $@

$(SAN_DIR) $(VG_DIR) $(PERF_DIR):
	mkdir -p $@

# ASan/UBSan stress + corruption harness; distinct exit codes 42/43 let it
# tell clean rejections (exit 1) apart from sanitizer aborts (see README §6).
stress-san: $(BLD_DIR)/huffzip_san
	bash $(TST_DIR)/stress_san.sh
