# 4. Compilation & Execution Instructions

[← Back to README](../README.md)

## Prerequisites

Go 1.27.5 (the module declares `go 1.27.5`, the latest stable Go release) and `make`. **No C compiler, no OpenSSL, no external dependencies** — the whole program is standard-library Go (`crypto/sha256`, `crypto/subtle`, `bufio`, …), so `go build` produces a single statically-contained binary with no runtime library dependencies on every platform.

Standard layout:

```text
huffzip/
├── Makefile            # build/test wrappers (go build / go test)
├── go.mod              # module huffzip
├── README.md
├── docs/07-test-cases-and-verification.md  # test guide (ladder, counts, conventions)
├── .gitignore          # ignores build/
├── cmd/
│   └── huffzip/
│       ├── main.go     # CLI / interactive menu (wiring only)
│       └── main_test.go
├── internal/
│   ├── ops/            # compress / decompress / verify (+ ops_test.go)
│   ├── header/         # .huf header I/O (+ header_test.go)
│   ├── bitstream/      # MSB-first bit I/O (+ bitstream_test.go)
│   ├── huffman/        # min-heap / tree / code generation (+ huffman_test.go)
│   ├── digest/         # SHA-256 helpers (+ digest_test.go)
│   ├── engine/         # pluggable codecs v1/v2/v3 + registry (+ engine_test.go)
│   └── util/           # little/big-endian serialization (+ util_test.go)
├── tests/
│   └── test_huffzip.sh    # edge/corruption/engine suite (make test-full)
└── build/              # compiled binary (gitignored): huffzip, test_huff/ scratch
```

## Recommended: Makefile

```sh
make        # go build ./cmd/huffzip -> build/huffzip
make test   # go test ./... (unit + integration tests)
make test-race  # go test -race ./...
make test-full  # full suite (tests/test_huffzip.sh: edge + engine cases)
make run    # quick compress/decompress/verify round-trip smoke test
make clean  # removes build/ and scratch archives
```

## Linux

**Ubuntu / Debian (glibc) and Fedora / RHEL (glibc):**

```bash
sudo apt update && sudo apt install golang-go make   # or: sudo dnf install golang make
make
```

**Alpine Linux (musl):**

```bash
apk add --no-cache go make
make
```

Because the binary is pure Go with no libc dependency, the same source builds identically on glibc and musl hosts — the resulting binary is statically self-contained on both (see Releases below).

Manual compile (any distro):

```bash
go build -o build/huffzip ./cmd/huffzip
```

## macOS

```bash
brew install go     # or download from https://go.dev/dl/
make
```

No Homebrew OpenSSL dance is needed (contrast with the C version's [Known Issues](./10-known-issues.md)): `crypto/sha256` is part of the Go standard library, and `go build` statically links everything into one portable binary.

## Windows

```powershell
# PowerShell (winget) or the go.dev installer:
winget install GoLang.Go
make   # via MSYS2/MinGW64 make, or directly:
go build -o build\huffzip.exe .\cmd\huffzip
```

Notes for Windows builds:

- Run builds from a shell whose `go` is on `PATH`; the binary is a single `.exe` with **no DLL dependencies** (unlike the C build, which needs `libcrypto-3-x64.dll` beside the exe unless statically linked) — ship just `huffzip.exe`.
- `make test`/`make test-full` shell loops work under MSYS2 bash; `test-full` needs `python3` and `dd` from MSYS2 packages. The Go unit tests (`make test`) need nothing beyond the Go toolchain.

## Build flags you may want

| Goal | How |
| ---- | --- |
| Debug build with symbols | `go build -o build/huffzip ./cmd/huffzip` (Go embeds symbols by default; `go build -gcflags='-N -l'` disables optimizations for debugging) |
| Race detector (tests) | `make test-race` → `go test -race ./...` (see §6 Diagnostics; never profile a race build) |
| Release (optimized, stripped) | `go build -ldflags='-s -w' -o build/huffzip ./cmd/huffzip` (strips symbol/DWARF tables) |
| Cross-compile (any target) | `GOOS=linux GOARCH=arm64 go build -o build/huffzip ./cmd/huffzip` — archives produced stay byte-identical on every target |
| Plug an engine out (build tag) | `make ENGINES_V3=0` (→ `-tags no_engine_v3`), or `go build -tags no_engine_v1 ./cmd/huffzip` — see below |
| v3-only binary | `make engines-check` builds/runs a v3-only binary; or `make ENGINES_V1=0 ENGINES_V2=0` |

### Engine plug-in/out (build tags)

Mirrors C's `-DENABLE_ENGINE_VN=0` compile-time switches. Each engine (`engine_v1.go` / `engine_v2.go` / `engine_v3.go`) carries a `!no_engine_vN` build constraint with a stub counterpart registering nothing, so a plugged-out engine is truly absent (`-e vN` fails with "Unknown engine"). The default engine falls back to the newest remaining registered engine (v3 → v2 → v1); at least one engine must remain.

```sh
make                              # all engines (default v3 → HUF2)
make ENGINES_V3=0                 # v1+v2 only; default falls back to v2 (HUF1)
make ENGINES_V1=0 ENGINES_V2=0    # v3 only
make GO_BUILD_TAGS="no_engine_v2 no_engine_v3"  # v1 only
make engines-check                # smoke-build a v3-only binary + round-trip
go build -tags no_engine_v3 -o build/huffzip ./cmd/huffzip
./build/huffzip engines           # lists only the registered engines
```

`CGO_ENABLED=0` is exported by the Makefile, keeping the binary pure-stdlib static with **zero external dependencies** (no `go.sum`) in every configuration.
| Static / portable binary | default Go build is already static; add `-ldflags='-s -w'` for a trimmed release |

## Releases

There is no installer and no package-manager release yet — a *release* is simply: a clean build on the target platform, all tests green, and the (single-file) binary packaged with a checksum. Repeat per platform:

**Linux (glibc or musl — identical pure-Go build):**

```bash
make clean && make && make test && make test-full
GOOS=linux GOARCH=amd64 go build -ldflags='-s -w' -o build/huffzip ./cmd/huffzip
tar czf huffzip-linux-x86_64.tar.gz -C build huffzip
shasum -a 256 huffzip-linux-x86_64.tar.gz   # publish alongside the tarball
```

**Linux (Alpine/musl):** identical — the pure-Go binary needs no musl-specific flags. (Contrast with the C version, which needed `-static` + `-lcrypto -ldl -pthread` against musl OpenSSL.)

**macOS:**

```bash
make clean && make && make test && make test-full
GOOS=darwin GOARCH=arm64 go build -ldflags='-s -w' -o build/huffzip ./cmd/huffzip   # or -amd64 on Intel
tar czf huffzip-macos-arm64.tar.gz -C build huffzip       # or -macos-x86_64 on Intel
shasum -a 256 huffzip-macos-*.tar.gz
```

The macOS binary is fully self-contained (no Homebrew dylib to bundle or re-sign paths for — contrast with the C version's `libcrypto` install-name dance).

**Windows:**

```powershell
make clean; make; make test; make test-full   # MSYS2 MINGW64 shell
GOOS=windows GOARCH=amd64 go build -ldflags='-s -w' -o build\huffzip.exe .\cmd\huffzip
tar czf huffzip-windows-x86_64.tar.gz -C build huffzip.exe
```

(One `.exe`, no accompanying DLLs — the C version's "ship the DLL or link `-static`" dilemma does not exist here.)

**Versioning rule of thumb:** archives are format-versioned (`HUF1`, v1; `HUF2`, v2). Never change the tree ordering, header layout, or bit order without bumping the version constants in `internal/header` (`FmtHUF1`/`FmtHUF2`) — otherwise old archives silently become unreadable. A release that only touches internals (same bytes out) needs no version bump; `go test ./...` + the C-oracle byte-compare in [Contributing](./09-contributing.md) guard this.

[← Back to README](../README.md)
