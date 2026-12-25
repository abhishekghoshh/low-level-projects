# 6. Test Cases & Verification Script

[← Back to README](../README.md)

There are three test levels (plus one external oracle). Run them in order — unit first (fast, pinpoints the faulty module), then the integration/CLI suites, then the byte-compatibility oracle against the C implementation. All must pass before submitting a change (see [Contributing](./09-contributing.md)).

```mermaid
flowchart LR
    U["Unit tests<br/>cargo test (lib)<br/>30 checks · per-module"] --> I["Integration + CLI<br/>cargo test<br/>tests/integration.rs · cli.rs"]
    I --> O["Fixture oracle<br/>tests/oracle.rs<br/>precomputed C bytes"]
    O --> X["Cross-implementation oracle<br/>cmp vs c/huffzip binary<br/>both directions"]
    X --> D["Release smoke + clippy/fmt<br/>make test · make clippy"]
    D --> R{"all green?"}
    R -- "yes" --> OK["safe to submit"]
    R -- "no" --> FIX["fix · smallest failing<br/>module first"]
    FIX --> U
```

## How to Run the Tests

**All tests** (unit + integration + oracle + CLI, 56 tests):

```sh
cargo test
# running 30 tests (lib unit tests)
# running 7 tests (cli) · 16 tests (integration) · 3 tests (oracle)
# test result: ok. 56 passed; 0 failed
```

Plug-out feature subsets run the same suite (engine-specific tests self-skip when their engine is compiled out):

```sh
cargo test --no-default-features --features v3      # v3-only
cargo test --no-default-features --features v1,v2   # HUF1-only
make plugout-check                                  # v3-only build + run smoke
```

Or via the Makefile wrapper: `make test`.

Run a single suite or a single test by name:

```sh
cargo test --test oracle            # just the byte-fixture oracle
cargo test deterministic_codes      # just the worked-example tree test
cargo test --release                # same suite, optimized build
```

The verbs print their C-mirroring summaries to stdout and `Error: ...` lines to stderr during the run — that noise is **expected** during negative tests (corrupt/tampered fixtures); the check that matters is the `test result: ok` summary and the exit code. With backtraces: `RUST_BACKTRACE=1 cargo test`.

**Quick round-trip** (one tiny compress→decompress→verify cycle through the binary):

```sh
cargo run --release -- compress sample.txt sample.huf
cargo run --release -- decompress sample.huf sample_restored.txt
cargo run --release -- verify sample.huf sample_restored.txt
cmp sample.txt sample_restored.txt && echo "round-trip OK"
```

## Test inventory (56 tests)

| Suite | Tests | Covers |
| ----- | ----- | ------ |
| lib unit: `util` | 3 | LE put/get round-trips + extremes, exact byte order; BE (`put_u64_be`/`get_u64_be`) order for v2/v3 words |
| lib unit: `sha256` | 6 | SHA-256 vectors (empty, `abc`); `analyze_input` freq/size/digest over `aabbc`; 4-way `analyze_input_v2` == baseline on every chunking; chunk-size independence; constant-time compare; missing-file failure |
| lib unit: `huffman` | 4 | Empty/single-symbol edges; deterministic codes (`a=1,b=00,c=010,d=011`); id tie-breaking; rebuild determinism; 256-symbol prefix-freeness |
| lib unit: `bitstream` | 6 | Writer padding (0/5/7 bits), MSB-first assembly; reader round-trip; 64-bit writer/reader round-trip (C vector, pad 5) + byte-agreement with the per-bit writer + clean-EOF rejections; I/O error vs clean EOF |
| lib unit: `header` | 5 | HUF1 round-trip + empty; HUF2 304-byte + empty 48-byte round-trips and `huff_header_byte_size` (2352 max); `huff_prepare_header` padding math (HUF1/HUF2/singleton); rejections: bad magic/version/padding, magic/version mismatch, truncation, unsorted/duplicate, zero freq, sum mismatch/overflow, count/size inconsistency, `count > 256`; HUF2: incomplete Kraft, over-subscription, length > 56, active-count mismatch, single-symbol length ≠ 1 |
| lib unit: `engine` | 2 | Registry lookups/defaults/best-for-format under the current feature set; listing format ([active], format tags) |
| lib unit: `engine_v2` | 2 | Packed `FastCode` == bit codes (incl. >64-bit Fibonacci slow markers); flat tree + LUT contents; NULL-tree safety |
| lib unit: `engine_v3` | 2 | Canonical KAT (`a=0/1,b=10/2,c=110/3,d=111/3` + LUT prefixes `0x000/0x800/0xC00/0xE00`); Kraft limiting to 56 with exact equality |
| `tests/integration.rs` | 16 | Default + per-engine round-trips (text/empty/single/all-bytes/one-byte); same-path guards; v1/v2 HUF1 byte-identity + cross-decode; v3 HUF2 smaller header (2352→304) on full alphabet; HUF1/HUF2 auto + explicit-matching decode; explicit mismatched `-e` rejected with **no** partial output (both directions) + non-strict auto-switch succeeds; deep Fibonacci fixture (>12-bit paths, >64-bit HUF1 fallback, v1==v2); corrupt/truncated/tampered rejection (both formats); missing-input clean failure |
| `tests/oracle.rs` | 3 | Precomputed C fixture bytes per engine: v1/v2 == HUF1 fixture (86 B), v3 == HUF2 fixture (306 B), fixtures decompress (auto + explicit); tampered fixture rejected (hash mismatch, garbled output kept as in C) |
| `tests/cli.rs` | 7 | Bad usage → usage + exit 1 (incl. too-many-args); `-h`/`--help` exit 0 with default + listing; `--list-engines` + `engines`; unknown/missing engine name → guidance + exit 1; menu exit on `5`/EOF, invalid-option re-prompt; menu option 4 live engine switch (compress writes HUF1, decompress auto-detects); order-independent `-e` (before/after subcommand, `=` form) + v1/v2 CLI byte-identity + explicit matching/mismatched decompress (no partial output); full CLI + menu round-trip |

Scratch files for the integration/CLI/oracle suites live in unique subdirectories of `std::env::temp_dir()` (one per test, removed on success) — no extra dev-dependencies, no `build/` scratch dir to manage.

## Cross-implementation oracle (the byte-compatibility guarantee)

The Rust port promises **byte-identical `.huf` archives to the C implementation per engine** (v1/v2 ↔ HUF1, v3 ↔ HUF2). `tests/oracle.rs` pins this for the worked example with fixture bytes captured from the C binary, but the full guarantee is checked against the live C binary over a corpus — run it after any internal change:

```sh
# from the workspace root; requires c/huffzip/build/huffzip built (make there)
BIN=rust/huffzip/target/release/huffzip
CB=c/huffzip/build/huffzip
mkdir -p /tmp/huff-oracle && cd /tmp/huff-oracle
python3 - <<'PY'
import os
open('empty.bin','wb').close()
open('one.bin','wb').write(b'Z')
open('single.txt','wb').write(b'A'*1000)
open('text.txt','wb').write(b'The quick brown fox jumps over the lazy dog.\n'*2000)
open('all256.bin','wb').write(bytes(range(256))*40)
open('rand1m.bin','wb').write(os.urandom(1024*1024))
chunk=b'2026-12-24 INFO svc=edge status=200 bytes=412 latency_ms=3\n'
open('skew5m.log','wb').write(chunk*(5*1024*1024//len(chunk)+1))
PY
for f in empty.bin one.bin single.txt text.txt all256.bin rand1m.bin skew5m.log deep.bin deep2.bin; do
  for eng in v1 v2 v3; do
    "$BIN" -e $eng compress "$f" rust.huf >/dev/null && "$CB" -e $eng compress "$f" c.huf >/dev/null
    cmp rust.huf c.huf || { echo "ARCHIVE MISMATCH $f $eng"; exit 1; }
    "$BIN" decompress c.huf r.out >/dev/null && cmp "$f" r.out || { echo "RUST<-C FAIL $f $eng"; exit 1; }
    "$CB" decompress rust.huf c.out >/dev/null && cmp "$f" c.out || { echo "C<-RUST FAIL $f $eng"; exit 1; }
  done
  echo "OK $f (v1,v2,v3 byte-identical both directions)"
done
echo "ALL CROSS-COMPAT OK"
```

Corpus: empty, single byte, 1000×`A`, text, all-256-bytes binary, ~1 MB random, skewed text, and two Fibonacci deep-code fixtures (C test 7c shape + raw fib counts forcing >12-bit and >64-bit paths). Verified passing on macOS (Apple Silicon, rustc 1.100) at engine-port time: 27 archive comparisons (9 files × 3 engines) byte-identical in both directions, plus restored-byte equality both ways.

> **A note on the tampered-fixture control:** flipping a mid-payload byte decodes to *wrong* bytes, so decompression reaches the re-hash step and fails with a SHA-256 mismatch. Like the C version, the garbled restored file is **kept** for inspection in that case (only decode/IO errors remove partial output). `tests/oracle.rs` asserts exactly this, including the exact garbled bytes. Corrupt *mid-payload*, never the tail — tail flips can land in padding bits and silently "heal".

## Test ladder (run in this order)

| Level | Command | What it proves | Time |
| ----- | ------- | -------------- | ---- |
| 1. Unit | `cargo test` (lib) | Each module correct in isolation (30 tests) | seconds |
| 2. Suites | `cargo test` (all) | Library verbs + binary CLI/menu end-to-end (56 tests) | seconds |
| 3. Oracle | fixture test + `cmp` vs C binary, both directions | Byte-identical archives with the C implementation | seconds |
| 4. Hygiene | `cargo fmt --check`, `cargo clippy --all-targets -- -D warnings` (default + plug-out feature sets), `cargo test --release`, `make test-full` shell smoke | Style/lint bar + optimized-build behaviour | seconds–1 min |

All four must pass before submitting. A failure at level *N* usually means the bug is in that module — fix the smallest failing unit first.

## Conventions worth copying

**Conventions for new tests:**

- Plain `#[test]` functions; no external test framework or dev-deps. Scratch dirs are unique per test under `std::env::temp_dir()` and removed best-effort at the end.
- Known-answer vectors must be machine-verified (`shasum -a 256`, `python3 -c "import hashlib; ..."`) before embedding — never hand-copy hex from memory. (The oracle fixture's digest bytes were re-derived from the C binary's own output for exactly this reason.) Prefer cross-checks (two code paths agree) when a constant could drift.
- Negative tests assert the *error kind* (`HuffError::HashMismatch`, `is_err()`) and the *filesystem aftermath* (no partial output, or kept garbled output on hash mismatch) — not just failure.
- Every rejection path in `header.rs`/`bitstream.rs` has a negative unit test; every verb-level guard (same-path, missing input) has an integration test.

## Adding tests for a new project (checklist)

- [ ] One `#[cfg(test)]` module per `src/` module + `tests/` suites for verbs/CLI
- [ ] Known-answer vectors machine-verified; cross-checks preferred
- [ ] Every rejection/error path has a negative test (exit `1`, clean msg)
- [ ] Integration cases: empty · minimal · repetitive · large · binary · random · corrupt (mid-payload) · tampered-output
- [ ] Determinism oracle: byte-compare against the reference implementation on a corpus
- [ ] Makefile targets: `build` / `test` / `clippy` / `fmt` / `clean`
- [ ] Record test counts here and in §6 of the docs; keep them honest

---

[← Back to README](../README.md)
