# 7. Build, Configuration & Execution

[← Back to README](../README.md)

## 7.1 Build

```sh
make            # → build/miniredis-server (objects in build/obj/, mirroring src/)
make clean      # rm -rf build/
make test       # = tests/smoke_test.sh (see doc 08)
make san        # ASan+UBSan variant (clean rebuild; never mix with others)
make vg         # -O1 -g, no sanitizers (Valgrind/leaks target)
make perf-bin   # -O2 -g (profiling target)
```

Flags: `-std=c23 -O2 -Wall -Wextra -Wpedantic` plus `-D_POSIX_C_SOURCE=200809L`; links `-lpthread` only. Backend by `UNAME_S`: **Linux → `ae_epoll.c`, Darwin/BSD → `ae_kqueue.c`** (macosOS clang has no epoll; the kqueue backend is the tested path on this machine). `make` alone must work everywhere — no pkg-config detection needed (zero external deps).

Per-platform notes:

- **Linux (glibc/musl):** `cc` + pthread; epoll backend.
- **macOS:** Apple clang; kqueue backend. `_POSIX_C_SOURCE` exposes `CLOCK_MONOTONIC`/`kevent` correctly under `-std=c23`.
- **Windows/MSYS2:** not supported (POSIX sockets/epoll/kqueue are the design target); use WSL.

## 7.2 Configuration

Precedence: defaults < config file < CLI. Unknown directives/flags are **hard errors** (loud failure beats silent misconfiguration). File format: `key value` per line, `#` comments.

| Directive | Default | Notes |
|---|---|---|
| `port` | 6379 | 1..65535 |
| `bind` | `127.0.0.1` | use `0.0.0.0` for all interfaces |
| `maxmemory` | `0` (unlimited) | plain bytes or `KB/MB/GB`/`K/M/G` (1024-based) |
| `maxmemory-policy` | `volatile-lru` | all policies in doc 04; `-approx` aliases accepted |
| `dir` | `.` | created best-effort at startup |
| `dbfilename` | `dump.rdb` | RDB name inside `dir` |
| `appendfilename` | `appendonly.aof` | AOF name inside `dir` |
| `appendonly` | `no` | `yes` enables AOF open + replay |
| `appendfsync` | `everysec` | `always` \| `everysec` \| `no` |
| `save` | `900 1`, `300 10`, `60 10000` | `<seconds> <changes>` pairs (≤8); `save ""` clears all (disables shutdown-save) |
| `daemonize` | `no` | simple fork+setsid (see doc 09) |

CLI overrides mirror the file: `--port`, `--maxmemory`, `--maxmemory-policy`, `--dir`, `--dbfilename`, `--appendonly yes|no`, `--appendfsync`, `--daemonize yes|no`, and `--config <file>` (loaded when seen, so later flags override it). `--key=value` also works.

```sh
./build/miniredis-server --config miniredis.conf
./build/miniredis-server --port 6380 --maxmemory 512MB \
    --maxmemory-policy allkeys-lfu --appendonly yes --dir /tmp/mr
```

## 7.3 Trying it

```sh
# RESP (python one-liner against a running server)
python3 -c "import socket;s=socket.create_connection(('127.0.0.1',6379));s.sendall(b'*3\r\n\$3\r\nSET\r\n\$3\r\nfoo\r\n\$3\r\nbar\r\n');print(s.recv(64))"
# HTTP
curl http://127.0.0.1:6379/api/stats
curl -X POST -d '{"value":"x"}' http://127.0.0.1:6379/api/keys/foo
curl http://127.0.0.1:6379/            # the embedded SPA
```

Startup prints `miniredis 1.0.0 is ready to accept connections`. Errors are one `Error: …` line to stderr with `EXIT_FAILURE` and cleanup on every path.
