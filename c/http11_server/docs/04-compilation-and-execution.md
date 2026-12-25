# 4. Compilation & Execution Instructions

[← Back to README](../README.md)

### Prerequisites

A C23 compiler + `make`, POSIX threads, and **SQLite3 development headers/library** (`-lsqlite3`):

```bash
# Ubuntu / Debian
sudo apt update && sudo apt install build-essential libsqlite3-dev pkg-config

# Fedora / RHEL
sudo dnf install gcc make sqlite-devel pkgconf-pkg-config

# Alpine (musl)
apk add --no-cache build-base sqlite-dev pkgconf

# macOS (Apple clang + system/Homebrew sqlite)
brew install sqlite   # if /usr/include/sqlite3.h is absent; else nothing to install
```

### Recommended: Makefile

```sh
make          # builds ./server (warning-free with -Wall -Wextra)
make run      # build + run on http://localhost:8080
make clean    # removes objects, ./server, todos.db
```

Your `Makefile` uses `?=` overrides — e.g. `make CC=clang`, or a custom `CFLAGS`/`LDFLAGS` (note: overriding `CFLAGS` drops the defaults entirely; include `-std=c23 -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc` yourself). Library objects are `src/http.o`/`src/rest.o` (`LIB_OBJS`), ready for future unit tests per `AGENTS.md` §9.

Manual compile (any platform with sqlite3):

```bash
gcc -std=c23 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc \
  src/core/http.c src/core/rest.c src/core/json.c src/business/db.c src/business/todo_handlers.c src/business/interceptors.c src/main.c -o build/server -lsqlite3 -lpthread
```

### Linux

Works as-is on Ubuntu/Debian (glibc), Fedora/RHEL, and **Alpine/musl** (`apk add build-base sqlite-dev pkgconf`). The server is single-binary + `todos.db` + `public/` — tar those three for a release:

```bash
make clean && make
tar czf http11_server-linux-x86_64.tar.gz server public
shasum -a 256 http11_server-linux-x86_64.tar.gz
```

### macOS (Apple Clang + Homebrew)

```bash
make            # clang is `gcc` here; sqlite3 usually resolves via the SDK/Homebrew
make run        # http://localhost:8080
```

If `sqlite3.h` is missing: `brew install sqlite`, then `make CFLAGS="-std=c23 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -I$(brew --prefix sqlite)/include" LDFLAGS="-L$(brew --prefix sqlite)/lib -lsqlite3 -lpthread"`. See [Known Issues](./09-known-issues.md) for the macOS search-path trap.

### Windows (MSYS2 / MinGW-w64)

```bash
# In an MSYS2 MINGW64 shell:
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-sqlite3 mingw-w64-x86_64-pkg-config
make run        # prints server.exe path handling via MSYS2; keep public/ alongside
```

Ship `server.exe` + `libsqlite3-0.dll` (+ pthread runtime from MinGW) with `public/`, or link sqlite statically where available.

### Build flags you may want

| Goal | How |
| ---- | --- |
| Debug with symbols | `make CFLAGS="-std=c23 -g -O0 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc"` |
| ASan + UBSan (per `AGENTS.md` §9.4) | build separately: `gcc -std=c23 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc src/*.c -o server_san -lsqlite3 -lpthread` — never Valgrind/perf this binary |
| Clean Valgrind target | same without `-fsanitize` (`-O1 -g -fno-omit-frame-pointer`) → `server_vg` |
| Release profiling target | `-O2 -g -fno-omit-frame-pointer` → `server_perf` (perf/Instruments/`sample`) |

### Releases

A *release* = clean build + smoke test (below) + tarball of `server` + `public/` (+ runtime DLLs on Windows/macOS-with-Homebrew-sqlite) with a `sha256` checksum, per platform. On first run the server creates `todos.db` next to the working directory — run it from the project root so `./public` and `todos.db` land where expected.

[← Back to README](../README.md)
