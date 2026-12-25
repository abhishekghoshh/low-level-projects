# 7. Contributing — How to Get Started

[← Back to README](../README.md)

New to the codebase? Work through this in order — each step takes minutes and by the end you've seen every module.

## 0. Set up (5 minutes)

```sh
# install Go 1.27.5 and make (§4), then:
make clean && make        # build/huffzip appears
make test                 # all packages ok
make run && make test-full
```

If `go build` fails with "module not found", you're building from the wrong directory — run `make` from the project root (`go.mod` there). There is no OpenSSL/Homebrew setup step (contrast with the C version): the standard library is all you need.

## 1. Read in this order

1. **Theory (§1–2)** — the `.huf` format and the two-pass algorithm. This is the contract everything else must preserve.
2. **`internal/header/header.go`** — the format constants, the `Header` struct, and the single writer/reader pair. Skim the fields; you'll see them in every file.
3. **`cmd/huffzip/main.go`** — `main()` dispatch, then the menu. Smallest file; shows how the three verbs are invoked.
4. **`internal/ops/ops.go`** — `CompressFile` (Pass 1 → tree → padding pre-compute → header → Pass 2), `DecompressFile`, `VerifyDecompressedFile`. The main story; everything else is a helper for one of these.
5. **`internal/engine`** — the three codecs (v1/v2/v3) and the registry; read `engine.go` (types + v2/v3 tables), then `engine_v1.go` → `engine_v2.go`/`fast64.go` → `engine_v3.go`.
6. **`internal/util` → `internal/digest` → `internal/huffman` → `internal/bitstream` → `internal/header`** — the leaf packages, roughly bottom-up. Each is small and independently testable.
7. **Tests** — `internal/huffman/huffman_test.go` (start here: shows exactly what "deterministic" means with `a=5,b=2,c=1,d=1`), then `internal/header/header_test.go` for the validation rules, `internal/engine/engine_test.go` for the canonical KAT, then `internal/ops/ops_test.go` for end-to-end use.

[`internal/huffman/huffman.go`](../internal/huffman/huffman.go) and [`internal/header/header.go`](../internal/header/header.go) are the best first contributions' targets — self-contained, heavily unit-tested.

## 2. Make a change safely

1. **Keep the build clean.** `gofmt -l .` empty, `go vet ./...` clean, `go test ./...` green are the bar; any new issue is a regression. Match the existing style: exported identifiers doc-commented, `lowerCamelCase` unexported helpers, `UPPER`-initial exported names, errors wrapped with `%w`, one responsibility per file/package.
2. **Document every function.** Each function carries a doc comment (name-first Go convention: what it does + why for non-obvious parts); new exported functions need one, new unexported helpers get one too. Non-obvious *why*s get an inline comment; restating the *what* does not.
3. **Add/extend a unit test** in the package's `*_test.go` — every package already has one. New edge case? New `TestXxx` (table-driven with `t.Run` for matrices). Integration-affecting change? Also extend `internal/ops/ops_test.go` or `tests/test_huffzip.sh`.
4. **Run the full ladder:** `go test ./... && make run && make test-full`. Also run `go test -race ./...` for anything touching shared state or the bitstream (§6).
5. **Guard determinism.** Archive bytes must not change unless you intend a format change. Quick oracle: compress a known file with the old binary (`git stash` / previous build) and the new one — `cmp` must be silent. Stronger: the two-way C-oracle byte-compare in [06 · Test Cases](./07-test-cases-and-verification.md). If bytes *do* change, you changed tree ordering, header layout, or bit order: bump `header.Version`, note it in the PR, and expect old archives to become unreadable by design.

## 3. Where things live (one package per concern)

| File | Owns | Don't put here |
| ---- | ---- | -------------- |
| `cmd/huffzip/main.go` | argv/menu parsing only | any compression logic |
| `internal/ops/ops.go` | format-aware driver verbs, cleanup discipline | serialization/codec details |
| `internal/engine/*.go` | engines v1/v2/v3, registry, fast/canonical tables | container pipeline (that's `ops`) |
| `internal/header/header.go` | on-disk header bytes (HUF1+HUF2) + validation | tree building |
| `internal/bitstream/*.go` | per-bit + 64-bit packing/unpacking, EOF audits | Huffman semantics |
| `internal/huffman/*.go` | heap, tree, code table, depths/Kraft limiting | I/O |
| `internal/digest/digest.go` | `crypto/sha256` plumbing (Analyze + AnalyzeV2) | file-format knowledge |
| `internal/util/util.go` | LE/BE conversion (`encoding/binary`) | everything else |

Good first tasks: a new validation case in `header.Read` + test; an `Analyze` boundary test (empty, exactly 64 KiB, 64 KiB ± 1 via a chunk-controlled reader); a new engine (define v4's callbacks in `internal/engine`, add one registration line — no caller changes). Avoid: changing `nodeLess` ordering, `LimitCodeLengths` tie-breaks, or the header layouts without a version bump — all three are byte-compared against the C oracle.

## 4. Submitting

Keep diffs focused (one concern per change), mention which test levels you ran, and call out any archive-byte changes explicitly. CI-shaped checklist: `make` clean → `go test ./...` green → `make run` green → `make test-full` green → (if internals changed) oracle `cmp` silent or version bump noted.

[← Back to README](../README.md)
