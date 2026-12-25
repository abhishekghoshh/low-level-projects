# Known Issues

[← Back to README](../README.md)

## Go 1.27.5 required (`go.mod` floor)

`go.mod` declares `go 1.27.5` (latest stable). Older toolchains refuse to build with:

```text
note: module requires Go 1.27.5
```

Fix: upgrade Go (`brew upgrade go` on macOS, `sudo apt install golang-go` on Debian/Ubuntu, or the installer from
<https://go.dev/dl/>). Nothing in the code needs newer features — the
floor simply pins a sane, widely-available baseline.

## Deviations from the C version (behavioral)

The archive formats (HUF1 and HUF2) and console output are byte/string-identical to the C version, with these deliberate behavioral differences:

1. **Hash mismatch on decompress removes the output.** The C `decompress_file` reports `Integrity Check : FAILED` but *keeps* the restored file for inspection; this port removes it, honoring the "partial output removed on any failure" rule uniformly. (The file is a failed integrity check either way — never trust it.)
2. **Pass 2 rewinds via `Seek` on the open file** (as C's `fseek` does), erroring cleanly with "must be a seekable file" on non-seekable inputs. Output bytes on regular files are identical.
3. **Summary/guidance writers are injectable.** `ops.Stdout` / `ops.Stderr` (defaults `os.Stdout`/`os.Stderr`) exist so the interactive menu and tests can capture output; the CLI path leaves them at the defaults, so terminal output matches the C `printf` output. The strict engine-mismatch guidance goes to `ops.Stderr`.
4. **Engine plug-out uses Go build tags** (`-tags no_engine_vN`, Makefile `ENGINES_VN=0`) instead of C preprocessor defines; the fallback semantics (newest remaining registered engine; at least one required) are identical.
5. **Length limiting lives in `internal/huffman`** (`ExtractDepths`, `LimitCodeLengths`) rather than in the engine package, keeping the `header → huffman` dependency acyclic; the algorithm and tie-breaks are byte-identical to C's `engine_v3.c`.

## Race detector unavailable on some architectures

`go test -race` only supports linux/amd64, linux/arm64, darwin/amd64, darwin/arm64, and windows/amd64. On other GOARCH targets the build fails before running any test. Fix: run the race suite on a supported host (CI is the usual place); the plain `go test ./...` suite runs everywhere.

## Corrupt-mid-payload test flakiness (inherited caveat)

Flipping bytes *near the tail* of an archive can land in the trailing padding bits and "heal" the file (the flip changes only zero-padding). The shell suite and ops tests therefore corrupt **mid-payload** bytes where real code bits live. If you add corruption tests, follow the same rule — see `TestCorruptArchiveRejected`.

[← Back to README](../README.md)
