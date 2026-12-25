#!/usr/bin/env bash
# test_allocator.sh — End-to-end suite driving the real allocator binary.
#
# The binary is a demo dispatcher (arena / heap / threads), so this
# suite checks each demo's exit status and key output markers, bad-arg
# handling, and determinism (same output across repeated runs).
# Exit-code discipline mirrors stress_san.sh: clean runs exit 0; the
# sanitizer binary must never exit 42/43 (see README §8).
#
# Usage:  make test-full        (builds build/allocator first)
#         ALLOC_BIN=/path/to/bin bash tests/test_allocator.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN="${ALLOC_BIN:-$PROJECT_ROOT/build/allocator}"

if [ ! -x "$BIN" ]; then
    echo "error: $BIN not found — run 'make' first" >&2
    exit 1
fi
BIN_ABS="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

echo "allocator binary: $BIN_ABS"

echo "=== 1. All demos in one run ==="
OUT="$("$BIN_ABS")"
echo "$OUT" | grep -q "arena demo"          || fail "arena demo marker missing"
echo "$OUT" | grep -q "heap demo"           || fail "heap demo marker missing"
echo "$OUT" | grep -q "threads demo"        || fail "threads demo marker missing"
echo "$OUT" | grep -q "hand-off block after owner exit" || fail "hand-off marker missing"
echo "$OUT" | grep -q "allocated on worker, freed on main" || fail "hand-off text missing"
echo "$OUT" | grep -q "canary ok"           || fail "canary check failed in demo"
echo "  PASS all demos run and report"

echo "=== 2. Individual demo modes ==="
"$BIN_ABS" arena   >/dev/null || fail "arena mode exited nonzero"
"$BIN_ABS" heap    >/dev/null || fail "heap mode exited nonzero"
"$BIN_ABS" threads >/dev/null || fail "threads mode exited nonzero"
"$BIN_ABS" --help  >/dev/null || fail "--help exited nonzero"
echo "  PASS arena / heap / threads / --help"

echo "=== 3. Bad arguments rejected ==="
rc=0
"$BIN_ABS" bogus >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 1 ] || fail "unknown demo should exit 1, got $rc"
rc=0
"$BIN_ABS" arena heap >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 1 ] || fail "extra args should exit 1, got $rc"
echo "  PASS bad args exit 1"

echo "=== 4. Determinism: repeated full runs are byte-identical ==="
OUT2="$("$BIN_ABS")"
[ "$OUT" = "$OUT2" ] || fail "output differs between runs"
echo "  PASS deterministic output"

echo "=== 5. Repeated threaded runs (destructor/quarantine stability) ==="
for i in 1 2 3 4 5; do
    "$BIN_ABS" threads >/dev/null || fail "threads run $i failed"
done
echo "  PASS 5 consecutive threaded runs"

echo
echo "ALL INTEGRATION TESTS PASSED!"
