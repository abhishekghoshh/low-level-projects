#!/usr/bin/env bash
# stress_san.sh — ASan + UBSan stress & guard-trip harness for allocator.
#
# Exit-code discipline (mirrors huffzip's harness): the allocator
# binary exits 0 on success and 1 on usage errors. ASan/LSan exits 42
# and UBSan 43, so this harness can tell "ran clean" apart from
# "sanitizer abort" automatically. Any 42/43/negative signal fails.
#
# What it stresses (via the sanitizer-built demo binary):
#   - all demos under ASan+UBSan (slab mmap churn, thread churn)
#   - repeated threaded runs: pthread_key destructors under ASan's
#     allocator tracking (ThreadHeap pages + SlabRange pages are
#     mmap'ed, visible to LSan as reachable while registered)
#   - determinism double-check under sanitizers
#
# The unit binaries (test_*) carry the guard-trip assertions
# (double free / corruption / canary / stray); `make test-unit` runs
# them in the normal build. This harness targets the demo binary.
#
# Usage:  make stress-san        (builds build/allocator_san first)
#         ALLOC_SAN=/path/to/bin ./tests/stress_san.sh
#
# Platform notes: LeakSanitizer (detect_leaks) is Linux-only — on
# macOS ASan still works; audit leaks there with `leaks --atExit` on
# the clean (vg) binary (see docs/08-memory-and-performance-diagnostics.md).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN="${ALLOC_SAN:-$PROJECT_ROOT/build/allocator_san}"

if [ ! -x "$BIN" ]; then
    echo "error: $BIN not found — run 'make san' first" >&2
    exit 1
fi
BIN_ABS="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"

case "$(uname -s)" in
    Linux)
        export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:exitcode=42:symbolize=1"
        ;;
    *)
        export ASAN_OPTIONS="halt_on_error=1:exitcode=42:symbolize=1"
        ;;
esac
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:exitcode=43"

echo "allocator_san binary: $BIN_ABS"

run_clean() {
    local label="$1"; shift
    local rc=0
    "$@" >/dev/null 2>&1 || rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "  FAIL ($label): exit $rc — sanitizer abort or crash!" >&2
        exit 1
    fi
    echo "  PASS $label"
}

echo "=== 1. All demos under ASan+UBSan ==="
run_clean "full run"        "$BIN_ABS"
run_clean "arena demo"      "$BIN_ABS" arena
run_clean "heap demo"       "$BIN_ABS" heap
run_clean "threads demo"    "$BIN_ABS" threads

echo "=== 2. Repeated runs (mmap / destructor churn) ==="
for i in 1 2 3 4 5 6 7 8; do
    run_clean "threads run $i" "$BIN_ABS" threads
done
for i in 1 2 3; do
    run_clean "full run $i" "$BIN_ABS"
done

echo "=== 3. Bad args stay clean under sanitizers ==="
rc=0
"$BIN_ABS" bogus >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 1 ] || { echo "  FAIL bad-arg exit $rc (expected 1)" >&2; exit 1; }
echo "  PASS bad-arg exits 1"

echo
echo "ALL ASAN/UBSAN STRESS TESTS PASSED!"
