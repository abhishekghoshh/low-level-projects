# 4. Compilation & Execution Instructions

[← Back to README](../README.md)

## Prerequisites

A Rust toolchain (edition 2024; developed and tested with rustc/cargo 1.100) and `make` (optional — every target is a thin `cargo` wrapper). No C compiler, no OpenSSL, no `pkg-config`: the sole dependency is the pure-Rust `sha2` crate, fetched from crates.io on first build (or vendored via `cargo vendor` for offline machines).

Standard layout:

```text
huffzip/
├── Cargo.toml          # package manifest (edition 2024, sha2 = "0.10")
├── Cargo.lock          # pinned versions — commit it
├── Makefile            # cargo wrappers (see below)
├── README.md
├── docs/07-test-cases-and-verification.md  # test guide (ladder, counts, conventions)
├── .gitignore          # ignores /target, *.huf
├── src/
│   ├── main.rs         # CLI / interactive menu (wiring only)
│   ├── lib.rs          # library root + format constants
│   ├── compress.rs     # format-aware driver (compress/decompress/verify)
│   ├── engine.rs       # HuffEngine registry
│   ├── engine_v1.rs    # v1 baseline HUF1
│   ├── engine_v2.rs    # v2 optimized HUF1 (fast helpers shared with v3)
│   ├── engine_v3.rs    # v3 canonical HUF2
│   ├── header.rs       # HUF1+HUF2 header I/O + Kraft validation
│   ├── bitstream.rs    # MSB-first bit I/O + 64-bit accumulator I/O
│   ├── huffman.rs      # deterministic BinaryHeap tree + codes
│   ├── sha256.rs       # sha2 hashing helpers
│   ├── util.rs         # little-endian serialization
│   └── error.rs        # HuffError
├── tests/
│   ├── integration.rs  # library round-trips + corruption rejection
│   ├── oracle.rs       # precomputed C-fixture byte-identity check
│   └── cli.rs          # binary exit codes + menu behaviour
└── target/             # cargo build output (gitignored): debug/ + release/
```

## Recommended: Makefile (cargo wrappers)

```sh
make            # cargo build --release → target/release/huffzip
make test       # cargo test (56 tests: unit + integration + oracle + CLI)
make test-full  # shell smoke E2E (round-trip, v1/v2 identity, mismatch rejection)
make clippy     # cargo clippy --all-targets -- -D warnings
make fmt        # cargo fmt
make plugout-check  # v3-only plug-out build + run smoke (override PLUGOUT_FEATURES)
make clean      # cargo clean (removes target/)
```

Plain cargo equivalents: `cargo build`, `cargo build --release`, `cargo test`, `cargo clippy --all-targets`, `cargo fmt`, `cargo clean`. There is nothing Makefile-specific to learn.

## Engine plug in/out (Cargo features, mirroring `-DENABLE_ENGINE_VN=0`)

Engines are Cargo features (`Cargo.toml`): `default = ["v1", "v2", "v3"]`. At least one feature must remain enabled; the default compress engine then falls back to the newest remaining registered engine (v3 > v2 > v1), exactly as in C. Feature flags never add dependencies (the sole dependency stays `sha2`):

```sh
cargo build --release                                            # v1+v2+v3 (default)
cargo build --release --no-default-features --features v3        # v3 only (HUF2)
cargo build --release --no-default-features --features v1,v2     # HUF1 only
cargo build --release --no-default-features --features v1        # v1 only
make FEATURES="--no-default-features --features v3"              # via Makefile
make plugout-check                                               # v3-only smoke
make plugout-check PLUGOUT_FEATURES="--no-default-features --features v1"
```

A plug-out build's `--list-engines` shows only the registered engines, and decompressing an archive whose format no registered engine speaks fails cleanly (`No registered engine supports archive format HUF1.`). Building with *no* engine features yields an empty registry whose verbs fail cleanly (`No compression engines registered`).

## Linux

**Ubuntu / Debian (glibc, GCC or Clang toolchain available but unused):**

```bash
sudo apt update
sudo apt install build-essential curl   # only to install rustup if needed
# Recommended Rust install (rustup):
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
make                        # or: cargo build --release
```

**Fedora / RHEL (glibc):**

```bash
sudo dnf install cargo rustc   # distro packages work too
make
```

Edition 2024 needs rustc 1.85 or newer; the 1.100.1 toolchain used for development here builds it warning-free. (The code also uses `u64::div_ceil`, stable since 1.73.)

**Alpine Linux (musl libc):**

```bash
apk add --no-cache rust cargo   # or rustup with the musl target
cargo build --release
# Fully static musl binary (portable — no libc at all):
rustup target add x86_64-unknown-linux-musl
cargo build --release --target x86_64-unknown-linux-musl
```

Because hashing is pure Rust (`sha2`), there is no OpenSSL linkage to resolve on any distro — glibc and musl builds produce identical archives.

## macOS (Apple Silicon or Intel)

```bash
# rustup (recommended) or Homebrew:
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
# …or: brew install rust
make
```

No Homebrew OpenSSL dance is needed (contrast the C port's Known Issue): `sha2` compiles from source, so `cargo build --release` works on a fresh machine with only the toolchain installed.

## Windows

**Native (MSVC or GNU toolchain via rustup):**

```powershell
winget install Rustlang.Rustup
cargo build --release
# binary at target\release\huffzip.exe
```

**MSYS2 / MinGW-w64 (optional):**

```bash
# In an MSYS2 MINGW64 shell:
pacman -S mingw-w64-x86_64-rust
make                        # produces target/release/huffzip.exe
```

Notes for Windows builds:

- The binary is a single `.exe` with **no runtime DLLs** (pure-Rust hashing; the MSVC CRT is statically linked by default on `x86_64-pc-windows-msvc`). Ship the `.exe` alone.
- All file I/O is binary on every platform (`File` read/write bytes), so archives are identical to the Linux/macOS builds — no CRLF translation hazards.
- `make test` (cargo test) works under PowerShell, cmd, and MSYS2 bash; test scratch files go to `%TEMP%` via `std::env::temp_dir()`.

## Cross-compilation

```bash
rustup target add x86_64-unknown-linux-musl aarch64-apple-darwin x86_64-pc-windows-gnu
cargo build --release --target x86_64-unknown-linux-musl
cargo build --release --target aarch64-apple-darwin
cargo build --release --target x86_64-pc-windows-gnu   # → huffzip.exe
```

Pure-Rust dependencies cross-compile cleanly; no C compiler is required for the default targets.

## Build flags you may want

| Goal | How |
| ---- | --- |
| Debug build with symbols | `cargo build` (dev profile: `-g`, unoptimized) |
| Release build (optimized) | `cargo build --release` (profile sets `lto = true`) |
| Release with debug symbols (for profilers) | `RUSTFLAGS="-C debuginfo=2" cargo build --release` |
| Warnings as errors (CI) | `cargo clippy --all-targets -- -D warnings` |
| Offline / vendored deps | `cargo vendor vendor && cargo build --offline` |
| Static musl binary (Linux) | `cargo build --release --target x86_64-unknown-linux-musl` |

## Releases

There is no installer and no package-manager release yet — a *release* is simply: a clean build on the target platform, all tests green, and the (single-file) binary packaged with a checksum. Repeat per platform:

**Linux (Ubuntu/Debian, glibc):**

```bash
make clean && make && make test
tar czf huffzip-linux-x86_64.tar.gz -C target/release huffzip
shasum -a 256 huffzip-linux-x86_64.tar.gz   # publish alongside the tarball
```

**Linux (Alpine, musl — statically linked, portable):**

```bash
rustup target add x86_64-unknown-linux-musl
cargo build --release --target x86_64-unknown-linux-musl
cargo test --release --target x86_64-unknown-linux-musl   # sanity-check
tar czf huffzip-linux-musl-x86_64.tar.gz -C target/x86_64-unknown-linux-musl/release huffzip
```

**macOS:**

```bash
make clean && make && make test
tar czf huffzip-macos-arm64.tar.gz -C target/release huffzip       # or -macos-x86_64 on Intel
shasum -a 256 huffzip-macos-*.tar.gz
```

The binary is self-contained (no dylib dependencies beyond the system libc), so the tarball runs anywhere the matching OS/arch does.

**Windows:**

```powershell
cargo clean; cargo build --release; cargo test
Compress-Archive -Path target\release\huffzip.exe -DestinationPath huffzip-windows-x86_64.zip
Get-FileHash huffzip-windows-x86_64.zip -Algorithm SHA256
```

**Versioning rule of thumb:** archives are format-versioned (`HUF1` v1, `HUF2` v2). Never change the tree ordering, header layout, or bit order without bumping `HUFF_VERSION` (in `src/lib.rs`) — otherwise old archives silently become unreadable. A release that only touches internals (same bytes out) needs no version bump; `cargo test` (especially the `tests/oracle.rs` fixture) + the cross-implementation `cmp` oracle in Contributing guard this.

[← Back to README](../README.md)
