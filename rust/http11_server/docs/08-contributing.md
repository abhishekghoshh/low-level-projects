# 8. Contributing — How to Get Started

[← Back to README](../README.md)

## Setup

```bash
cargo --version        # stable toolchain, edition 2024 (Unix-like OS)
make test              # 73 tests must pass before anything else
make test-full         # curl smoke against the release binary
```

## Ground rules (mirrors the C project's AGENTS.md spirit)

- **Behaviour parity first.** Routes, envelopes, error strings, negotiation rules, chunked framing, and the SQLite schema are a contract with the C server and the copied frontend. Changing any of them needs a test in the same commit and a note in §9.
- **Wiring stays thin.** `src/main.rs` registers; it does not implement. New behaviour goes in `core/` (domain-free) or `business/` (todo domain), one responsibility per file, like C.
- **From-scratch is load-bearing.** No web framework, no async runtime, no std networking types — syscalls via `libc`, threads via `std::thread`. The banned-identifier grep (§6) must stay at zero hits. The crate set is deliberate (rusqlite/serde/serde_json/libc); justify any addition in the PR description; pin via committed `Cargo.lock`.
- **Prepared statements only** for SQL; bound parameters always.
- **Every `unsafe` block documents WHY** — the invariant that makes it sound. Every function/struct carries a `///` doc comment (the house taste rule); keep it up.
- Run the gates before pushing: `cargo fmt --all`, `cargo clippy --all-targets -- -D warnings`, `cargo test`, `make test-full`, and the grep gate.

## Adding a route (checklist)

1. Handler in `src/business/todo_handlers.rs` (`fn(&Context, &mut Response)`; `json_error` for C-shaped errors).
2. Register in `build_app` — mind ordering (specific routes before `/:id`).
3. Unit test the pure logic; raw-wire test if framing/wire behaviour is involved (`tests/raw_wire.rs`).
4. Update §5 (API) and §3 (function reference) in the same commit.

## Adding negotiation/format behaviour

Negotiation lives in `core::rest::negotiate_accept` (pure, table-tested); transcoding in `core::plain`. Interceptor wiring in `business::interceptors`. Keep the pure functions socket-free so `cargo test --lib` covers them.

## Docs

`README.md` is a table of contents only. Prose goes in the numbered file it belongs to (§1 architecture, §2 algorithms, §3 reference, §4 build/run, §5 API, §6 tests, §7 diagnostics, §8 this file, §9 known issues). Update §9 whenever you accept a deviation from the C server.
