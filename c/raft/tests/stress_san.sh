#!/usr/bin/env bash
# stress_san.sh — ASan/UBSan harness for the raft sim suite (workspace section 9.4).
#
# Runs build/test_raft_san (linked with -fsanitize=address,undefined and
# -fno-sanitize-recover=all) and maps exit codes:
# 0 pass -> PASS
# 1 clean assertion failure -> FAIL (protocol regression)
# 42 AddressSanitizer/LeakSanitizer -> FAIL (memory error)
# 43 UndefinedBehaviorSanitizer -> FAIL (UB)
# >128 signal (SIGSEGV/SIGABRT/...) -> FAIL (crash)
#
# LeakSanitizer is Linux-only; on macOS the sanitizer binary still reports
# ASan/UBSan errors (leak auditing there is via `leaks` on the vg binary,
# see docs/07). ASAN_OPTIONS is set accordingly per-OS.
set -u

BIN="${1:-build/test_raft_san}"
if [ ! -x "$BIN" ]; then
 echo "stress_san: $BIN not found (run: make san)" >&2
 exit 1
fi

if [ "$(uname -s)" = "Linux" ]; then
 export ASAN_OPTIONS="detect_leaks=1:abort_on_error=0"
else
 export ASAN_OPTIONS="detect_leaks=0:abort_on_error=0"
fi
export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"

"$BIN"
rc=$?

case $rc in
 0) echo "PASS: sanitizer run clean (ASan+UBSan, no reports)"; exit 0 ;;
 1) echo "FAIL: clean assertion failure (exit 1) — protocol regression" >&2; exit 1 ;;
 42) echo "FAIL: ASan/LSan report (exit 42) — memory error or leak" >&2; exit 42 ;;
 43) echo "FAIL: UBSan report (exit 43) — undefined behavior" >&2; exit 43 ;;
 *) if [ $rc -gt 128 ]; then
 echo "FAIL: crash by signal $((rc - 128)) (exit $rc)" >&2
 else
 echo "FAIL: unexpected exit $rc" >&2
 fi
 exit 1 ;;
esac
