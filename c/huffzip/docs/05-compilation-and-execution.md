# 4. Compilation & Execution Instructions

[← Back to README](../README.md)

## Prerequisites

A C23 compiler (`gcc` or `clang`) and `make`, plus the OpenSSL development headers (`libssl-dev` / `openssl-devel` / Homebrew `openssl@3`).

Standard layout:

```text
huffzip/
├── Makefile            # build (OpenSSL auto-detection)
├── README.md
├── docs/07-test-cases-and-verification.md  # test guide (ladder, counts, conventions)
├── PROMPT.md           # reusable bootstrap prompt distilled from this project
├── .gitignore          # ignores build/
├── include/
│   └── huffzip.h       # shared types & prototypes
├── src/
│   ├── main.c          # CLI / interactive menu
│   ├── compress.c      # compress / decompress / verify
│   ├── header.c        # .huf header I/O
│   ├── bitstream.c     # MSB-first bit I/O
│   ├── huffman.c       # min-heap / tree / code generation
│   ├── sha256.c        # OpenSSL EVP helpers
│   └── util.c          # little-endian serialization
├── tests/
│   ├── test_huffzip.sh    # 8-case edge/corruption suite (make test-full)
│   ├── stress_san.sh      # ASan/UBSan stress+corruption harness (make stress-san)
│   ├── test_util.c        # endian + SHA-256 unit tests
│   ├── test_huffman.c     # tree/code unit tests
│   ├── test_bitstream.c   # bit I/O unit tests
│   ├── test_header.c      # header I/O + validation unit tests
│   └── test_integration.c # compress/decompress/verify integration tests
└── build/              # objects + binaries (gitignored): huffzip, test_*, */huffzip_*
```

## Recommended: Makefile

```sh
make        # auto-detects OpenSSL (pkg-config, then Homebrew) — see Known Issues
make test   # quick compress/decompress/verify round-trip check
make test-unit  # C unit tests (tests/test_*.c, 118 checks)
make test-full  # full 8-case suite (tests/test_huffzip.sh)
make san vg perf-bin  # diagnostic builds (see §6 Memory & Performance Diagnostics)
make stress-san       # ASan/UBSan stress+corruption harness (tests/stress_san.sh)
make clean  # removes build/
```

## Linux

**Ubuntu / Debian (glibc, GCC or Clang):**

```bash
sudo apt update
sudo apt install build-essential libssl-dev pkg-config   # gcc/make + OpenSSL headers
make                                   # or compile manually (below)
```

**Fedora / RHEL (glibc):**

```bash
sudo dnf install gcc make openssl-devel pkgconf-pkg-config
make
```

Versions here (glibc 2.35+, gcc 11+, OpenSSL 3.x) are all supported; the code targets the OpenSSL EVP API, so 1.1.x and 3.x/4.x both work.

**Alpine Linux (musl libc):**

```bash
apk add --no-cache build-base openssl-dev pkgconf   # gcc/make + headers (musl)
make
```

musl builds fine with the same `make` — headers/libs resolve via `pkg-config` (or the default search paths), and the resulting binary is statically-linkable against musl if you want an Alpine-native artifact (see Releases below).

Manual compile (any distro, once headers are installed):

```bash
gcc -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip -lcrypto
```

With Clang, swap `gcc` for `clang` — flags are identical for this codebase.

## macOS (Apple Clang + Homebrew OpenSSL)

```bash
brew install openssl@3      # any openssl@* works; the Makefile auto-detects it
make                        # recommended — see Known Issues for why
```

Manual compile:

```bash
clang -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip \
  -I"$(brew --prefix openssl@3)/include" \
  -L"$(brew --prefix openssl@3)/lib" -lcrypto
```

> See [Known Issues](./10-known-issues.md) for why the bare `-lcrypto` command fails on macOS (Apple clang does not search Homebrew by default, and the SDK ships no OpenSSL headers) and for the alternative `make` / `pkg-config` / environment fixes. Note `gcc` on macOS *is* Apple clang — it errors the same way without the `-I`/`-L` flags above.

## Windows (MSYS2 / MinGW-w64)

```bash
# In an MSYS2 MINGW64 shell:
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-openssl mingw-w64-x86_64-pkg-config
make                        # produces build/huffzip.exe via the same Makefile
```

Manual compile:

```bash
gcc -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip.exe -lcrypto
```

Notes for Windows builds:

- Run from the **MINGW64** shell so the toolchain and OpenSSL are the matching 64-bit MinGW-w64 builds; mixing 32-/64-bit objects fails to link.
- By default the binary dynamically links `libcrypto-3-x64.dll` — ship `huffzip.exe` together with that DLL. The same package also ships static `libcrypto.a`, so you can link statically instead with `make CFLAGS="-std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude -static"`. Either ship the DLL alongside the exe *or* link `-static` — don't mix (a static exe still needs no DLL at runtime; a dynamic one needs it).
- The Makefile's `test`/`test-unit` shell loops also work under MSYS2 bash; `test-full` needs `python3` and `dd` from MSYS2 packages.

## Build flags you may want

| Goal | How |
| ---- | --- |
| Debug build with symbols | `make CFLAGS="-std=c23 -g -O0 -Wall -Wextra -Wpedantic -Iinclude"` |
| AddressSanitizer + UBSan (tests) | `make san` → `build/huffzip_san`, then `make stress-san` (see §6 Diagnostics; never Valgrind/perf this binary). For unit tests under sanitizers: `make test-unit CFLAGS="-std=c23 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -Wpedantic -Iinclude"` |
| Release (optimized, stripped) | `make` (already `-O2`); strip with `strip build/huffzip` (or `llvm-strip` on macOS) |
| Static binary (Linux) | `make CFLAGS="-std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude -static"` where static `libcrypto.a` is available (e.g. Alpine/musl, or glibc with `libssl-dev` static libs) |

## Releases

There is no installer and no package-manager release yet — a *release* is simply: a clean build on the target platform, all tests green, and the (single-file) binary packaged with a checksum. Repeat per platform:

**Linux (Ubuntu/Debian, glibc):**

```bash
make clean && make && make test-unit && make test-full
strip build/huffzip
tar czf huffzip-linux-x86_64.tar.gz -C build huffzip
shasum -a 256 huffzip-linux-x86_64.tar.gz   # publish alongside the tarball
```

**Linux (Alpine, musl — statically linked, portable):**

```bash
# in an Alpine container or VM:
apk add --no-cache build-base openssl-dev pkgconf
make CFLAGS="-std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude -static" \
     OPENSSL_LIBS="-lcrypto -ldl -pthread"
make test-unit   # sanity-check the static binary on musl
tar czf huffzip-linux-musl-x86_64.tar.gz -C build huffzip
```

**macOS:**

```bash
make clean && make && make test-unit && make test-full   # via Makefile (Homebrew OpenSSL)
tar czf huffzip-macos-arm64.tar.gz -C build huffzip       # or -macos-x86_64 on Intel
shasum -a 256 huffzip-macos-*.tar.gz
```

(On macOS the binary dynamically links Homebrew's `libcrypto` by absolute path recorded at link time, so it runs where Homebrew OpenSSL is installed — see Known Issues. For a fully self-contained `.app`/zip release, statically link OpenSSL or bundle the dylib and fix its install name with `install_name_tool`.)

**Windows:**

```bash
make clean && make && make test-unit && make test-full   # MINGW64 shell
# package exe + OpenSSL runtime DLL (or rebuild with -static, see above):
cp "$(pacman -Ql mingw-w64-x86_64-openssl | grep 'bin/libcrypto.*dll' | head -1 | cut -d' ' -f2)" build/
tar czf huffzip-windows-x86_64.tar.gz -C build huffzip.exe libcrypto-3-x64.dll
```

**Versioning rule of thumb:** archives are format-versioned (`HUF1`, v1). Never change the tree ordering, header layout, or bit order without bumping `HUFF_VERSION` — otherwise old archives silently become unreadable. A release that only touches internals (same bytes out) needs no version bump; `make test-unit` + the oracle check in Contributing guard this.

[← Back to README](../README.md)
