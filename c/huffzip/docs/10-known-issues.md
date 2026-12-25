# Known Issues

[← Back to README](../README.md)

## macOS: `openssl/crypto.h file not found` (or `library 'crypto' not found`)

On macOS, `gcc` is actually Apple clang (`/usr/bin/gcc`), and it does not search Homebrew's include/library directories by default. macOS ships no OpenSSL headers in the SDK (`/usr/include/openssl`, SDK `usr/include`), so the plain Linux-style command fails:

```text
$ gcc -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude \
    src/main.c src/compress.c src/header.c src/bitstream.c \
    src/huffman.c src/sha256.c src/util.c \
    -o build/huffzip -lcrypto
src/sha256.c:11:10: fatal error: 'openssl/evp.h' file not found
   11 | #include <openssl/evp.h>
1 error generated.
```

Even with the header path added, `-lcrypto` alone then fails to link (`ld: library 'crypto' not found`) unless the Homebrew lib path is given too.

The sources themselves are fine — they compile with zero warnings under `-Wall -Wextra -Wpedantic` once OpenSSL's paths are supplied. OpenSSL is expected to be installed via Homebrew (`brew install openssl`), which on Apple Silicon lives at `/opt/homebrew/opt/openssl` (e.g. `openssl@4`); on Intel it is `/usr/local/opt/openssl`.

### Fix 1 (recommended): use the Makefile

`make` in this directory auto-detects OpenSSL — first via `pkg-config --cflags --libs libcrypto`, then the well-known Homebrew prefixes (`/opt/homebrew/opt/openssl`, `/usr/local/opt/openssl`), then a bare `-lcrypto` — so it works on macOS/Homebrew and on Linux alike:

```sh
make
```

### Fix 2: direct gcc with Homebrew paths

```sh
gcc -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -I$(brew --prefix openssl)/include -o build/huffzip \
  -L$(brew --prefix openssl)/lib -lcrypto
```

### Fix 3: pkg-config

```sh
gcc -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip $(pkg-config --cflags --libs libcrypto)
```

### Fix 4: environment variables (keeps the original command verbatim)

```sh
export CPATH="$(brew --prefix openssl)/include:$CPATH"
export LIBRARY_PATH="$(brew --prefix openssl)/lib:$LIBRARY_PATH"
gcc -std=c23 -O2 -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip -lcrypto
```

No runtime flag is needed: the binary records Homebrew's absolute dylib path at link time, so `./build/huffzip` runs as-is. The original command works unchanged on Linux, where OpenSSL headers/libraries are in the default search paths.

[← Back to README](../README.md)
