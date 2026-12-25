# 4. Compilation & Execution Instructions

[← Back to README](../README.md)

Requires a stable Rust toolchain (edition 2024, rustc 1.100+) on a Unix-like OS (the server is built on POSIX syscalls via `libc`; see Platforms). No C compiler or system SQLite needed: rusqlite's `bundled` feature compiles SQLite from source into the binary.

## Build

```bash
make                 # cargo build --release → target/release/server
cargo build          # debug build (faster compile)
cargo build --release
```

Direct Cargo equivalents always work; the Makefile is a thin wrapper (`build/run/test/test-full/clippy/fmt/clean`).

## Run

```bash
make run                                   # port 8080, ./todos.db, ./public
cargo run --release                        # same defaults
PORT=18080 TODOS_DB=/tmp/x.db PUBLIC_DIR=./public ./target/release/server
./target/release/server --port 18080 --db /tmp/x.db --public ./public
./target/release/server 18080              # positional port
```

| Setting | Env | Flag | Default |
|---|---|---|---|
| Port | `PORT` | `--port <n>` or positional | `8080` |
| DB path | `TODOS_DB` | `--db <path>` | `todos.db` (CWD) |
| Static root | `PUBLIC_DIR` | `--public <dir>` | `./public` (CWD) |

Press Ctrl-C (SIGINT) or send SIGTERM for graceful shutdown: stop accepting, drain in-flight (≤5 s budget), close DB, exit 0. A second signal during drain exits 1 immediately (the handler `_exit(1)`s — in practice drain finishes in milliseconds, so this is an operator override for a genuinely stuck drain).

## Platforms / release notes

- **macOS/Linux** (primary): full feature set — syscalls, signals, `tm_gmtoff` plain-text due formatting, accept self-connect wake-up. `cargo build --release` produces a self-contained binary (bundled SQLite). For a fully static musl binary: `rustup target add x86_64-unknown-linux-musl && cargo build --release --target x86_64-unknown-linux-musl` — the `bundled` SQLite compiles under musl, and `tm_gmtoff` is available.
- **Other Unix**: builds; `localtime_r` offset falls back to UTC formatting where `tm_gmtoff` is unavailable (cosmetic only).
- **Windows**: not supported (POSIX sockets/signals are the point of this port; `libc` is a plain dependency, not cfg-gated).
- `Cargo.lock` is committed: dependency versions are pinned (rusqlite 0.44, serde/serde_json 1.0.230/1.0.157, libc 0.2 — see §3 glossary / `cargo tree` for the full graph). `cargo build --locked` reproduces exactly. The full dep tree is now single-digit crates (was ~100 with the framework stack).
- The binary name is `server` (like the C `build/server`); the library target `http11_server` in `src/lib.rs` exists so tests link everything except wiring, mirroring the C `LIB_OBJS` split.

## First run

Open `http://localhost:8080/` — the Materialize UI loads todos from `/api/todos`. `todos.db` is created in the CWD on startup with the C-identical schema; an existing C-created `todos.db` can be opened directly (idempotent migration adds `sort_order`/`due_at` if absent).
