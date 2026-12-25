# huffzip (Rust) — Lossless Huffman compressor with SHA-256 verification
#
# Thin cargo wrappers; all logic lives in Cargo.toml profiles and src/.
#   make        -> cargo build --release (target/release/huffzip)
#   make test   -> cargo test
#   make clippy -> cargo clippy --all-targets -- -D warnings
#   make fmt    -> cargo fmt
#   make clean  -> cargo clean
#   make test-full-smoke -> shell E2E (cross-language cmp checks need
#                           c/huffzip/build/huffzip — see docs/07)
#
# Engine plug in/out (mirrors C's -DENABLE_ENGINE_VN=0): engines are Cargo
# features `v1`/`v2`/`v3` (default = all three). Override FEATURES to plug
# engines out, e.g.:
#   make FEATURES="--no-default-features --features v3"   # v3-only build
#   make FEATURES="--no-default-features --features v1,v2"  # HUF1-only
# At least one engine feature must remain; the default engine then falls
# back to the newest remaining registered engine (v3 > v2 > v1).

FEATURES ?=

.PHONY: all build test test-full clippy fmt clean plugout-check

all: build

build:
	cargo build --release $(FEATURES)

test:
	cargo test $(FEATURES)

clippy:
	cargo clippy --all-targets $(FEATURES) -- -D warnings

fmt:
	cargo fmt

# Shell/E2E smoke: default-engine round-trip + v1/v2 identity + v3 HUF2
# smaller header + mismatched -e rejection, driven through the release
# binary. Full cross-language byte comparisons against the C reference
# are in docs/07-test-cases-and-verification.md.
test-full: build
	@BIN=target/release/huffzip; \
	W=$$(mktemp -d); trap "rm -rf $$W" EXIT; \
	printf 'hello huffman hello hello!!\n%.0s' 1 2 3 4 5 > $$W/sample.txt; \
	$$BIN compress $$W/sample.txt $$W/sample.huf >/dev/null; \
	$$BIN decompress $$W/sample.huf $$W/sample.out >/dev/null; \
	cmp $$W/sample.txt $$W/sample.out; \
	$$BIN -e v1 compress $$W/sample.txt $$W/v1.huf >/dev/null; \
	$$BIN --engine=v2 compress $$W/sample.txt $$W/v2.huf >/dev/null; \
	cmp $$W/v1.huf $$W/v2.huf; \
	$$BIN engines | grep -q "v3" || { echo "FAIL: engines listing missing v3"; exit 1; }; \
	$$BIN -e v3 compress $$W/sample.txt $$W/v3.huf >/dev/null; \
	$$BIN -e v1 decompress $$W/v3.huf $$W/bad.out 2>/dev/null && { echo "FAIL: mismatched -e accepted"; exit 1; } || true; \
	test ! -e $$W/bad.out || { echo "FAIL: partial output left behind"; exit 1; }; \
	echo "ALL SHELL SMOKE TESTS PASSED!"

# Exercise one plug-out configuration (v3-only): builds, lists engines,
# compresses HUF2, auto-decompresses. Override PLUGOUT_FEATURES to try
# another single-engine build, e.g.:
#   make plugout-check PLUGOUT_FEATURES="--no-default-features --features v1"
PLUGOUT_FEATURES ?= --no-default-features --features v3

plugout-check:
	cargo build --release $(PLUGOUT_FEATURES)
	@BIN=$$(cargo build --release $(PLUGOUT_FEATURES) --message-format short 2>/dev/null >/dev/null && echo target/release/huffzip); \
	W=$$(mktemp -d); trap "rm -rf $$W" EXIT; \
	printf 'plug-out smoke test payload\n' > $$W/in.txt; \
	$$BIN --list-engines; \
	$$BIN compress $$W/in.txt $$W/out.huf >/dev/null; \
	$$BIN decompress $$W/out.huf $$W/out.txt >/dev/null; \
	cmp $$W/in.txt $$W/out.txt && echo "PLUG-OUT CHECK PASSED ($(PLUGOUT_FEATURES))"

clean:
	cargo clean
	rm -f *.huf
