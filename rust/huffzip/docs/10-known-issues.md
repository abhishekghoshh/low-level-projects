# Known Issues

[← Back to README](../README.md)

## First build needs network (crates.io index) — or vendor dependencies

Cargo downloads the `sha2` dependency (and its transitive crates) from crates.io on the first `cargo build`. On an offline/air-gapped machine the build fails with an index/network error:

```text
$ cargo build
    Updating crates.io index
error: failed to download `sha2 v0.10.9`
```

### Fix: vendor the dependencies (offline builds)

```sh
cargo vendor vendor
mkdir -p .cargo && cat > .cargo/config.toml <<'EOF'
[source.crates-io]
replace-with = "vendored-sources"

[source.vendored-sources]
directory = "vendor"
EOF
cargo build --release --offline
```

`Cargo.lock` (committed) pins exact versions, so vendored builds are reproducible everywhere.

## `cargo` / `rustc` not found after install

rustup installs into `~/.cargo/bin`, which may not be on `PATH` in a fresh shell:

```sh
source "$HOME/.cargo/env"   # or open a new terminal / add ~/.cargo/bin to PATH
```

Distro packages (`apt install cargo rustc`, `dnf install cargo`) put the tools on the default `PATH` instead.

## Debug vs release overflow behaviour

The dev profile enables overflow checks; release disables them. All user-data-controlled arithmetic in huffzip is written overflow-safe (checked frequency sums in `read_header`, mod-8 padding accumulation, checked `total + n` in `analyze_input`), so behaviour is identical in both profiles — and `cargo test --release` (level 4 of the ladder in [06](./07-test-cases-and-verification.md)) proves it. If you add new arithmetic on header fields, keep it checked.

## Seekable-input requirement (by design, inherited from C)

Compression streams the input twice (Pass 1 analysis + Pass 2 encode), so the input must be a seekable regular file. Piping via `/dev/stdin` or a FIFO fails cleanly with exit 1:

```text
$ huffzip compress /dev/stdin out.huf < file
Error: Cannot rewind input file '/dev/stdin' (must be a seekable file): ...
```

This matches the C version exactly (its `fseek` requirement); use a regular file path instead.

## Deliberate deviations from C (all documented, none affect archive bytes)

- **Registry is compile-time, not runtime-mutable.** C registers engines lazily/idempotently at runtime (`huff_register_engine` rejects NULL/incomplete/duplicate/full); Rust's registry is the feature-gated `builtin_engines()` list, validated the same way at construction. There is no public runtime-register API, because the Cargo features *are* the plug in/out mechanism — behaviour (names, formats, defaults, listings) matches C exactly for every feature subset.
- **Error reporting is typed, then printed once at the verb boundary.** C prints `Error: ...` inline and returns `bool`; Rust propagates `HuffError` and the verbs print the single line (plus the C-exact multi-line guidance for strict `-e` mismatches). Exit codes and messages match; library callers get values instead of stderr writes.
- **`engine_v2`/`engine_v3` helper modules compile in more feature subsets than C's guards.** So `huff_prepare_header` (HUF2 depth limiting) and the canonical builders stay available even in a v1-only build — same values, just more of the library compiled. Only engine *registration* is feature-gated, mirroring C.

## Non-UTF-8 paths

CLI arguments are taken as `String` (`std::env::args`), so a path that is not valid UTF-8 aborts argument parsing the way any Rust CLI would. The C version accepts arbitrary bytes except NUL. This is an accepted, documented deviation: pass paths are expected to be valid UTF-8 (true for virtually all local filesystems in practice); library callers can pass `Path`/`PathBuf` values directly with no UTF-8 constraint.

[← Back to README](../README.md)
