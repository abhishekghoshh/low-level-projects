# http11_server (Rust) — Makefile wrappers around Cargo.
#
# Layout (mirrors the C server's segments):
#   src/main.rs            Entry point / WIRING ONLY (config, registration, signals, run)
#   src/lib.rs             Library re-exports (C LIB_OBJS-except-main equivalent)
#   src/core/rest.rs         Accept parsing/q-values (C rest.c negotiation)
#   src/core/plain.rs        JSON -> plain-text transcode (C interceptors.c json_to_plain_text)
#   src/core/lru_cache.rs    Thread-safe bounded LRU + SWR pool (C lru_cache.c)
#   src/business/db.rs     SQLite store (C db.c)
#   src/business/todo_handlers.rs  CRUD handlers (C todo_handlers.c)
#   src/business/interceptors.rs   logger/cache/negotiation/headers middleware (C interceptors.c)
#   public/                Static assets (copied verbatim from the C frontend)
#   tests/                 Integration tests + shell smoke
#   docs/                  All human documentation
#
# The binary is `target/release/server` (package binary name `server`);
# `make run` serves on $PORT (default 8080) with ./todos.db + ./public.

CARGO ?= cargo

.PHONY: all build run test test-full test-drain test-queue clippy fmt clean

all: build

build:
	$(CARGO) build --release

run: build
	PORT=$${PORT:-8080} ./target/release/server

test:
	$(CARGO) test

test-full: build
	bash tests/test_http11_server.sh

# Drain/registry harness (C `make test-drain` parity): the unit
# tests in core::server (registry growth past 64, clean timed
# drain, forced shutdown counts, global-cap parking) run under
# cargo test. There is no stable-build sanitizer target: Rust's
# -Z sanitizer flags are nightly-only, and `cargo test` itself is
# the ASan-style harness here (overflow checks + the suite's
# concurrency assertions). Do NOT add nightly RUSTFLAGS to the
# default build — `make` must work on stable.
test-drain:
	$(CARGO) test --lib -- --test-threads=1 registry_growth clean_timed_drain lingerers global_cap stop_is_idempotent

# Per-route queue harness (C `make test-queue` parity): queued
# 200 admission, 429+Retry-After timeout, 503-on-stop wakeup over
# real wires (tests/raw_wire.rs).
test-queue:
	$(CARGO) test --test raw_wire route_queue

# NOTE on `make tsan` (C parity target): ThreadSanitizer for Rust
# requires `-Z sanitizer=thread` (nightly). Unavailable on stable;
# documented here and in docs/07 instead of faking a target that
# would break the stable build. The queue/drain suites above are
# the race-shape coverage that runs everywhere.

clippy:
	$(CARGO) clippy --all-targets -- -D warnings

fmt:
	$(CARGO) fmt --all

fmt-check:
	$(CARGO) fmt --all -- --check

clean:
	$(CARGO) clean
	rm -f todos.db todos.db-wal todos.db-shm
