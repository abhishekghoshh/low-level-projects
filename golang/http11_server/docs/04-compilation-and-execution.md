# 4. Compilation & Execution Instructions

[← Back to README](../README.md)

### Prerequisites

Go (developed against 1.26) and network access (or a warm module cache) for the direct dependencies: `modernc.org/sqlite` and `golang.org/x/sys` (the raw-syscall package — promoted to a direct dependency by `go mod tidy`). **No C compiler, no cgo, no system SQLite** — the driver is pure Go:

```bash
go version            # any recent toolchain
go mod download       # fetches deps (sqlite driver + x/sys/unix)
go mod tidy           # x/sys is a DIRECT dep now (imported by internal/core)
```

The syscall layer is Unix-only by design (`golang.org/x/sys/unix`: `socket`/`bind`/`listen`/`accept`/`read`/`write`/`setsockopt`/ `getpeername`/`getsockname`/`shutdown`/`close`). Linux and macOS are the tested platforms; Windows is out of scope for this port (the C original is POSIX too). The complete inventory — including deliberately unused calls (`poll`/`epoll`, `sendfile`, `MSG_*` flags) and why — is §10.2–§10.3 of [§10. Unix Syscalls & Design Decisions](10-syscalls-and-design-decisions.md).

### Recommended: Makefile

```sh
make          # builds ./build/server (CGO_ENABLED=0, static binary)
make run      # build + run on http://localhost:8080
make test     # build smoke (binary exists/executable)
make test-unit  # go test ./...
make test-race  # go test -race ./...
make test-full  # tests/test_http11_server.sh (real binary + curl)
make vet        # go vet ./...
make clean      # removes build/, ./server, todos.db
```

Manual equivalents (any Unix with Go):

```bash
CGO_ENABLED=0 go build -o build/server ./cmd/server
./build/server -port 8080            # flags: -port, -db, -static
PORT=18080 ./build/server            # env: PORT, DB_PATH, STATIC_DIR
go test ./...                        # unit + raw-wire integration (no stdlib HTTP client/server)
gofmt -l .                           # must print nothing
grep -rnE 'net/http|NewServeMux|ListenAndServe|httptest' --include='*.go' .   # must print nothing
```

### Per-platform notes

- **Linux:** `CGO_ENABLED=0 go build` produces a static binary; ship `server` + `public/` (+ a writable CWD for `todos.db`) as a tarball:
  ```bash
  make clean && make
  tar czf http11_server-linux-x86_64.tar.gz -C build server
  tar rf http11_server-linux-x86_64.tar.gz public
  shasum -a 256 http11_server-linux-x86_64.tar.gz
  ```
Note: on Linux, `shutdown()` on a listening socket wakes `accept()` with `EINVAL`. The Go server *also* self-connects (see §1/§9) — harmless there, essential on macOS.
- **macOS:** identical — no Homebrew SQLite needed. Cross-compile for Intel from ARM with `GOARCH=amd64 go build` (pure Go, no cgo).
- **Windows:** unsupported (`x/sys/unix` has no Windows target; the Winsock syscall surface differs). The C POSIX original shares this constraint.

### Build flags you may want

| Goal | How |
| ---- | --- |
| Debug with symbols | `go build -gcflags='all=-N -l' -o build/server ./cmd/server` |
| Race detector (never for profiling) | `go build -race -o build/server_race ./cmd/server` or `go test -race ./...` |
| Smaller binary | `go build -ldflags='-s -w'` |

### Releases

A *release* = clean build + `make test-unit` + `make test-full` + tarball of `server` + `public/` with a `sha256` checksum, per platform. On first run the server creates `todos.db` next to the working directory — run it from the project root so `./public` (or `-static`) and `todos.db` (or `-db`) land where expected:

```sh
./build/server                 # defaults: :8080, ./todos.db, ./public
./build/server -port 9000 -db /var/lib/todos.db -static /srv/public
```
