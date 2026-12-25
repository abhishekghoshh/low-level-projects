#!/usr/bin/env bash
# stress_san.sh — ASan + UBSan stress & corruption harness for http11_server.
#
# Exit-code discipline: the server returns HTTP statuses (not process
# exits) for bad input, so this harness judges by (a) process exit codes
# 42 (ASan/LSan) / 43 (UBSan) / signals = FAIL, and (b) HTTP responses
# staying well-formed (400/404/406) with the server still alive.
#
# Usage:  make stress-san        (builds build/server_san first)
#         ./tests/stress_san.sh  (expects build/server_san; run `make san`)
#         SERVER_SAN=/path/to/binary ./tests/stress_san.sh
#
# Platform notes: LeakSanitizer (detect_leaks) is Linux-only — on macOS
# ASan aborts if requested, so it is gated by OS below; audit leaks
# there with `leaks --atExit` on the clean (vg) binary instead.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN="${SERVER_SAN:-$PROJECT_ROOT/build/server_san}"

if [ ! -x "$BIN" ]; then
    echo "error: $BIN not found — run 'make san' first" >&2
    exit 1
fi
BIN_ABS="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/http11_stress.XXXXXX")"
mkdir -p "$WORK/public"
cp -r "$PROJECT_ROOT/public/." "$WORK/public/"
cd "$WORK"
echo "server_san binary: $BIN_ABS"
echo "working dir      : $WORK"
echo

case "$(uname -s)" in
    Linux)  export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:exitcode=42:symbolize=1" ;;
    *)      export ASAN_OPTIONS="halt_on_error=1:exitcode=42:symbolize=1" ;;
esac
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:exitcode=43"

"$BIN_ABS" > server.log 2>&1 &
SRV_PID=$!
cleanup() {
    kill "$SRV_PID" 2>/dev/null || true
    wait "$SRV_PID" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

for _ in $(seq 1 50); do
    curl -s -o /dev/null http://localhost:8080/api/todos 2>/dev/null && break || true
    sleep 0.1
done

assert_alive() {
    if ! kill -0 "$SRV_PID" 2>/dev/null; then
        echo "  FAIL: server died (see log):" >&2; tail -n 40 "$WORK/server.log" >&2; exit 1
    fi
    if grep -qE "AddressSanitizer|runtime error:" "$WORK/server.log"; then
        echo "  FAIL: sanitizer report (see log):" >&2; tail -n 60 "$WORK/server.log" >&2; exit 1
    fi
}

expect_code() { # expect_code <want> <curl-args...>
    local want="$1"; shift
    local code
    code=$(curl -s -o /dev/null -w '%{http_code}' "$@" 2>/dev/null || echo "000")
    [ "$code" = "$want" ] || { echo "  FAIL: want HTTP $want, got $code: $*" >&2; exit 1; }
}

echo "=== 1. Happy paths under ASan ==="
expect_code 201 -X POST http://localhost:8080/api/todos -H 'Content-Type: application/json' \
    -d '{"title":"stress","description":"s","priority":2}'
expect_code 200 http://localhost:8080/api/todos
expect_code 200 -H 'Accept: text/plain' http://localhost:8080/api/todos
expect_code 406 -H 'Accept: application/xml' http://localhost:8080/api/todos
assert_alive
echo "  PASS happy paths"

echo "=== 2. Malformed / hostile inputs (must stay well-formed) ==="
expect_code 400 -X POST http://localhost:8080/api/todos -H 'Content-Type: application/json' -d '{bad json'
expect_code 400 -X POST http://localhost:8080/api/todos -H 'Content-Type: application/json' -d '{}'
expect_code 400 -X POST http://localhost:8080/api/todos -H 'Content-Type: application/json' \
    -d '{"title":"unterminated}'
expect_code 404 http://localhost:8080/api/todos/999999
expect_code 400 --path-as-is 'http://localhost:8080/../src/db.c'
# Oversized body (>4 MiB Content-Length must be rejected, not buffered)
python3 -c "import sys; sys.stdout.write('x'*(5*1024*1024))" > /tmp/http11_big.txt
expect_code 400 -X POST http://localhost:8080/api/todos -H 'Content-Type: application/json' \
    --data-binary @/tmp/http11_big.txt || true
rm -f /tmp/http11_big.txt
assert_alive
echo "  PASS malformed inputs survived"

echo "=== 3. Deterministic mutation fuzz (200 flips) ==="
python3 - << 'PY'
import random, socket, sys
rng = random.Random(42)
base = (b"POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        b"Content-Length: 38\r\nConnection: close\r\n\r\n"
        b'{"title":"fuzzme","priority":2,"done":fals}')
for i in range(200):
    mut = bytearray(base)
    for _ in range(rng.randrange(1, 4)):
        mut[rng.randrange(len(mut))] ^= rng.randrange(1, 256)
    try:
        s = socket.create_connection(('localhost', 8080), timeout=3)
        s.sendall(bytes(mut))
        s.settimeout(2)
        try:
            resp = s.recv(8192)
        except socket.timeout:
            resp = b''
        s.close()
    except OSError:
        resp = b''
    # Any well-formed HTTP reply (or clean close) is fine; a crash shows
    # up as connection refused on the *next* iteration / assert_alive.
    if resp and not resp.startswith(b'HTTP/'):
        print(f"  note fuzz #{i}: non-HTTP reply {resp[:40]!r} (tolerated)")
print("  PASS 200 mutations sent (see assert_alive below)")
PY
assert_alive
echo "  PASS server alive + sanitizer-clean after fuzz"

echo
echo "ALL ASAN/UBSAN STRESS TESTS PASSED!"
