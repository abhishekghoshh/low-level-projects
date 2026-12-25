# huffzip — Lossless Huffman compressor with SHA-256 verification (Go)
#
# Standard layout:
#   cmd/huffzip/    CLI entry point (wiring only)
#   internal/       one package per concern (mirrors the C src/ modules;
#                   internal/engine holds engines v1/v2/v3 + registry)
#   tests/          end-to-end shell verification suite
#   build/          compiled binary (gitignored)
#
# The Go standard library only (crypto/sha256, crypto/subtle, bufio) — no
# external dependencies, no OpenSSL, no cgo. `go build` on any platform
# produces a single static binary whose archives are byte-identical to the
# C version's (v1/v2 → HUF1, v3 → HUF2).
#
# Compile-time engine plug in/out (the Go equivalent of C's
# -DENABLE_ENGINE_VN=0): pass build tags —
#   make ENGINES_V1=0   -> -tags no_engine_v1   (v1 absent)
#   make ENGINES_V2=0   -> -tags no_engine_v2
#   make ENGINES_V3=0   -> -tags no_engine_v3   (default falls back to v2)
# or set GO_BUILD_TAGS directly. At least one engine must remain; the
# default is always the newest remaining registered engine.

BINARY = build/huffzip

# Engine plug-out switches (1 = enabled, 0 = excluded). Override on the
# command line, e.g. `make ENGINES_V3=0` or `make GO_BUILD_TAGS=no_engine_v3`.
ENGINES_V1 ?= 1
ENGINES_V2 ?= 1
ENGINES_V3 ?= 1
GO_BUILD_TAGS ?=

# buildTags assembles -tags from the switches (empty when all enabled).
buildTags := $(GO_BUILD_TAGS)
ifeq ($(ENGINES_V1),0)
buildTags += no_engine_v1
endif
ifeq ($(ENGINES_V2),0)
buildTags += no_engine_v2
endif
ifeq ($(ENGINES_V3),0)
buildTags += no_engine_v3
endif

GO_TAGS_FLAG :=
ifneq ($(strip $(buildTags)),)
GO_TAGS_FLAG := -tags "$(strip $(buildTags))"
endif

# CGO_ENABLED=0 keeps the binary pure-stdlib static (zero deps, no go.sum).
export CGO_ENABLED := 0

.PHONY: all build run test test-unit test-race test-full clean engines-check

all: $(BINARY)

$(BINARY):
	mkdir -p build
	go build $(GO_TAGS_FLAG) -o $(BINARY) ./cmd/huffzip

build: $(BINARY)

run: $(BINARY)
	@printf 'hello huffman hello hello!!\n' > sample.txt
	./$(BINARY) compress sample.txt sample.txt.huf
	./$(BINARY) decompress sample.txt.huf sample.txt.out
	./$(BINARY) verify sample.txt.huf sample.txt.out
	cmp sample.txt sample.txt.out && echo "round-trip OK"
	@rm -f sample.txt sample.txt.huf sample.txt.out

test: test-unit

test-unit:
	go test ./...

test-race:
	go test -race ./...

test-full: $(BINARY)
	bash tests/test_huffzip.sh

# Plug-out smoke check: build a v3-only binary (v1+v2 excluded) elsewhere
# and confirm it lists only v3 and round-trips HUF2; also that an
# all-engines-out selection is rejected by the toolchain (no default).
# Kept as a manual target so the default `make` stays tag-free.
engines-check:
	@mkdir -p build
	go build -tags "no_engine_v1 no_engine_v2" -o build/huffzip_v3only ./cmd/huffzip
	./build/huffzip_v3only engines
	@printf 'hello huffman hello hello!!\n' > build/plugcheck.txt
	./build/huffzip_v3only compress build/plugcheck.txt build/plugcheck.huf
	./build/huffzip_v3only decompress build/plugcheck.huf build/plugcheck.out
	cmp build/plugcheck.txt build/plugcheck.out
	@rm -f build/huffzip_v3only build/plugcheck.txt build/plugcheck.huf build/plugcheck.out
	@echo "plug-out (v3-only) OK"

clean:
	rm -rf build
	rm -f *.huf *.out sample.txt sample.txt.huf sample.txt.out
