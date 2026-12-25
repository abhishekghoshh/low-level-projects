# 6. Test Cases & Verification Script

[← Back to README](../README.md)

There are three test levels. Run them in order — unit first (fast, pinpoints the faulty package), then the quick round-trip, then the full suite (slow, exercises real files end-to-end). All three must pass before submitting a change (see [Contributing](./09-contributing.md)).

```mermaid
flowchart LR
    U["Go unit tests<br/>make test (go test ./...)<br/>per-package *_test.go"] --> Q["Quick round-trip<br/>make run"]
    Q --> I["Integration suite<br/>make test-full<br/>8 cases · real binary + files"]
    I --> S["Diagnostics (as needed)<br/>go test -race · pprof · benchmarks<br/>§6 Memory & Performance Diagnostics"]
    S --> R{"all green?"}
    R -- "yes" --> OK["safe to submit"]
    R -- "no" --> FIX["fix · smallest failing<br/>package first"]
    FIX --> U
```

## How to Run the Tests

**Go unit tests** (per-package `*_test.go`, standard `go test` — no external fixtures, no test framework beyond `testing`):

```sh
make test
# go test ./...
# ok  huffzip/cmd/huffzip
# ok  huffzip/internal/bitstream
# ok  huffzip/internal/digest
# ok  huffzip/internal/header
# ok  huffzip/internal/huffman
# ok  huffzip/internal/ops
# ok  huffzip/internal/util
```

Run a single package/test directly (rebuilding first if you edited sources):

```sh
go test ./internal/huffman/ -run TestDeterministicCodesABCD -v
go test ./... -count=1        # bypass the result cache
```

The `Error: ...` lines some tests print during negative cases (bad magic, corrupt payload, …) are **expected** — the check that matters is the `go test` exit code and the `ok`/`FAIL` lines. With the race detector: `make test-race` (`go test -race ./...`).

**Quick round-trip** (one tiny compress→decompress→verify cycle):

```sh
make run        # "round-trip OK" on success
```

**Integration / verification suite** (driving the real `build/huffzip` binary on real files — empty, single-symbol, text, ~20 MB, arbitrary binary, random, corrupt archive, engine cases 7b–7e, tampered file):

```sh
make test-full                       # needs: make first, python3, dd
# …or run the script directly from anywhere:
./tests/test_huffzip.sh              # finds build/huffzip itself; honors $HUFFZIP
HUFFZIP=/path/to/other/huffzip ./tests/test_huffzip.sh   # test a different binary
```

It prints `=== Test N: ... ===` per case, `cmp`-verifies every round-trip, expects decompression of a mid-payload-corrupted archive to be **rejected** (exit 1, no partial output left), and finishes with `ALL TESTS PASSED!`. Artifacts land in `build/test_huff/` (gitignored); delete with `make clean`. On Windows use the MSYS2 MINGW64 shell (`pacman -S python dd` equivalents come with the base MSYS2 install).

### Cross-compat oracle (against the C binary)

Because the format must stay byte-identical to the C version, the strongest integration check is a two-way oracle — archives must be *identical bytes*, not merely round-trippable:

```sh
C=../../c/huffzip/build/huffzip     # oracle binary (adjust path)
G=./build/huffzip
W=$(mktemp -d); cd $W
# corpus: empty, single byte, 1000x'A', text, all-256-bytes binary,
# ~1MB random, ~5MB skewed text, deep-Fibonacci (deep.bin)
for f in empty.bin one.bin single.txt text.txt all256.bin rand1m.bin skew5m.txt deep.bin; do
  for e in v1 v2 v3; do
    $C -e $e compress $f c.huf >/dev/null; $G -e $e compress $f g.huf >/dev/null
    cmp c.huf g.huf && echo "$f $e ARCHIVES_IDENTICAL"
  done
  $C compress $f c.huf >/dev/null; $G compress $f g.huf >/dev/null
  cmp c.huf g.huf && echo "$f default ARCHIVES_IDENTICAL"
  $G decompress c.huf r.out >/dev/null && cmp $f r.out && echo "$f GO_DECODES_C_OK"
  $C decompress g.huf r.out >/dev/null && cmp $f r.out && echo "$f C_DECODES_GO_OK"
done
```

Verified against the C oracle (see the parity report): v1/v2 HUF1 and v3 HUF2 archives are byte-identical for empty/single/all-bytes/random/ deep fixtures, including the default (v3) engine.

Every corpus file must print all three lines; any `ARCHIVE_DIFF` is a format break (see [Contributing](./09-contributing.md)).

## Go Unit Tests (`make test`)

One `*_test.go` per package, using only the standard `testing` package and exiting non-zero on any failure:

| Package | Tests | Covers |
| ------- | ----- | ------ |
| `internal/util` | 6 | LE put/get round-trips + extremes; exact byte-order pins |
| `internal/digest` | 5 | SHA-256 known vectors (empty, `abc`); `Analyze` freq/size/digest + empty |
| `internal/huffman` | 7 | Empty/single-symbol edges; deterministic codes (`a=1,b=00,c=010,d=011`); rebuild determinism; equal-freq tie-break; 256-symbol prefix-freeness |
| `internal/bitstream` | 11 | Per-bit writer padding, MSB-first assembly, clean-EOF accept/reject matrix, I/O-error discrimination |
| `internal/engine` | 8 | Registry/default/best-for-format + duplicate rejection; packed `FastCode` ≡ `Code`; flat tree + full LUT; 64-bit writer/reader round-trip + pad accounting + length guards; canonical KAT (`a=0/1,b=10/2,c=110/3,d=111/3` + LUT prefixes `0x000/0x800/0xC00/0xE00`); Kraft limiting to 56 with exact equality |
| `internal/header` | 10 | HUF1 round-trip + byte-layout pin + rejection matrix; HUF2 round-trip (304 B) + empty (48 B); HUF2 rejections (length >56, count mismatch, incomplete/over-subscribed Kraft, single-symbol ≠1, truncation); `PrepareHeader` HUF2 depths + single-symbol=1; full 256-symbol header |
| `internal/ops` | 20 | Real-file round-trips; same-path/missing-input guards; corrupt rejection (no partial output); tampered `verify` failure; **engine matrix**: v1≡v2 byte-identity, v3 HUF2 magic, cross-decode + auto-decode + explicit matching decode, strict mismatch rejected (both directions, no partial output), default-is-v3, empty/single/all-bytes fixtures × every engine, deep-code (>12-bit/>64-bit) identity + round-trip, HUF2-smaller-header on full alphabet |
| `cmd/huffzip` | 7 | Menu line reader (LF/CRLF/EOF/over-long); menu exit on EOF/option 5; invalid-option continuation; full menu compress→decompress→verify flow; live engine switch (option 4) + unknown-name rejection |

Total: **75 test functions** across 8 packages (plus table-driven subtests). `go test ./...` must be all-green; `go test -race ./...` (`make test-race`) must also pass.

## Shell Verification Suite (`make test-full`)

The full suite lives in [`tests/test_huffzip.sh`](../tests/test_huffzip.sh) and validates every edge case — empty files, single-symbol files, text, large multi-MB files, arbitrary binaries, and corruption handling:

```sh
make test-full            # or directly: ./tests/test_huffzip.sh
```

It expects the binary at `build/huffzip` (run `make` first). Cases:

1. Empty file (0 bytes)
2. Single unique symbol (1000 copies of `'A'`)
3. Small text file (high redundancy) + `verify`
4. Large multi-MB file (~20 MB structured text — verifies streaming I/O)
5. Arbitrary binary file (the `huffzip` executable itself)
6. High-entropy random binary (incompressible — ensures no corruption)
7. Tampered/corrupted archive detection (mid-payload bit flip → rejected) 7b. Cross-engine HUF1 identity: `-e v1` vs `--engine=v2` archives `cmp`-identical, `engines` listing, both cross-decodes 7c. Deep-code Fibonacci fixture (>12-bit and >64-bit paths): v1≡v2 identical, cross-decode both ways 7d. v3 HUF2 (default): `HUF2` magic, smaller-than-v1 header on full alphabet, auto-decompress of both formats, explicit matching `-e`, after-subcommand `-e`, strict mismatch rejected with no partial output, `verify` for both formats 7e. Truncated and trailing-data archives rejected
8. Tampered restored file caught by `verify` (SHA-256 mismatch → rejected)

> **Note on Test 6 (random data):** Purely random bytes have maximum entropy (~8 bits/byte), so Huffman cannot shrink them — the archive will be slightly larger than the original due to the metadata header, and will still restore byte-for-byte with a passing SHA-256 check.

## Test ladder (run in this order)

| Level | Command | What it proves | Time |
| ----- | ------- | -------------- | ---- |
| 1. Unit | `make test` | Each package correct in isolation | seconds |
| 2. Quick | `make run` | One compress→decompress→verify round-trip | seconds |
| 3. Integration | `make test-full` | Real binary on real files, 8 cases | seconds–1 min |
| 4. Diagnostics | `make test-race` (+ pprof/benchmarks as needed) | Data-race freedom, hotspots, corruption resistance | minutes |

All four must pass before submitting. A failure at level *N* usually means the bug is in that package — fix the smallest failing unit first.

## Level 1 — conventions worth copying

**Conventions for new unit tests:**

- Standard `testing` package only; `TestXxx` names, table-driven subtests (`t.Run`) for rejection matrices, `t.TempDir()` for scratch files (auto-cleaned, never in the repo tree).
- Known-answer vectors must be machine-verified (`shasum -a 256`, `python3 -c "import hashlib; ..."`) before embedding — never hand-copy hex from memory. Prefer cross-checks (two independent code paths agree — e.g. `digest.Analyze` vs `sha256.Sum256`) when a constant could drift.
- In-memory streams via `bytes.Buffer` / `bytes.NewReader` / `strings.Reader`; scratch files only under `t.TempDir()` (tests) or `build/test_huff/` (shell suite).

## Level 2 — Quick round-trip (`make run`)

One tiny cycle: write `sample.txt` → compress → decompress → verify → `cmp`. Prints `round-trip OK`. Catches build/link breakage fast.

## Level 3 — Integration suite (`make test-full`)

Cases are itemized in the Shell Verification Suite below.

Ends with `ALL TESTS PASSED!`. **Corrupt mid-payload**, never the tail — tail flips can land in padding bits and silently "heal".

## Adding tests for a new project (checklist)

- [ ] One `*_test.go` per `internal/` package + `cmd/.../main_test.go`
- [ ] Known-answer vectors machine-verified; cross-checks preferred
- [ ] Every rejection/error path has a negative test (exit `1`, clean msg)
- [ ] Integration cases: empty · minimal · repetitive · large · binary · random · corrupt (mid-payload) · tampered-output
- [ ] Cross-compat oracle vs the C binary adapted (byte-compare both ways)
- [ ] Makefile targets: `test` / `test-race` / `test-full` / `run` / `clean`
- [ ] Record test counts here and in §6 of the docs; keep them honest

---

[← Back to README](../README.md)
