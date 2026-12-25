#!/usr/bin/env bash
# stress_san.sh — ASan + UBSan stress & corruption harness for huffzip.
#
# Exit-code discipline: huffzip returns 1 on a *clean* rejection (corrupt
# archive, missing file, ...). ASan/LSan is configured to exit 42 and UBSan
# to exit 43, so this harness can tell "correctly rejected" apart from
# "real bug / leak / crash" automatically. Any 42/43/negative signal fails.
#
# Usage:  make stress-san        (builds build/huffzip_san first)
#         ./tests/stress_san.sh  (expects build/huffzip_san; run `make san`)
#         HUFFZIP_SAN=/path/to/binary ./tests/stress_san.sh
#
# Platform notes: LeakSanitizer (detect_leaks) and /dev/stdin tricks are
# Linux-native. On macOS ASan/UBSan still work; leak auditing there uses
# `leaks --atExit` on the clean (vg) binary instead (see README §6).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN="${HUFFZIP_SAN:-$PROJECT_ROOT/build/huffzip_san}"

if [ ! -x "$BIN" ]; then
    echo "error: $BIN not found — run 'make san' first" >&2
    exit 1
fi
# Resolve to an absolute path (macOS `realpath` may be absent; fall back).
BIN_ABS="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/huff_stress.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

# 42 = ASan/LSan abort, 43 = UBSan abort. Clean huffzip failures exit 1.
# LeakSanitizer (detect_leaks) is Linux-only — requesting it on macOS makes
# ASan abort immediately ("detect_leaks is not supported on this platform").
# There, audit leaks separately with `leaks --atExit` on the vg binary.
case "$(uname -s)" in
    Linux)
        export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:exitcode=42:symbolize=1"
        ;;
    *)
        export ASAN_OPTIONS="halt_on_error=1:exitcode=42:symbolize=1"
        ;;
esac
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:exitcode=43"

echo "huffzip_san binary: $BIN_ABS"
echo "working dir       : $WORK"
echo

echo "=== 1. Generating test corpus ==="
python3 - "$WORK" <<'PY'
import os, sys, struct
w = sys.argv[1]

# Valid payloads hitting every branch in the compressor/decompressor
open(f"{w}/empty.bin", "wb").write(b"")
open(f"{w}/one_byte.bin", "wb").write(b"\x00")
open(f"{w}/single_sym.bin", "wb").write(b"A" * 100_000)
open(f"{w}/pad_nonzero.bin", "wb").write(b"aab")  # 3 bits -> padding_bits = 5
open(f"{w}/all_256.bin", "wb").write(bytes(range(256)) * 50)
open(f"{w}/skewed_10m.log", "wb").write(
    (b"2026-12-24 WARN worker=7 req=9f8a1b latency_ms=14 status=503\n"
     b"2026-12-24 INFO worker=2 req=1c4d2e latency_ms=2 status=200\n") * 85_000
)
open(f"{w}/random_1m.bin", "wb").write(os.urandom(1_048_576))

# Crafted malformed headers targeting every guard in read_header()
def hdr(magic=b"HUF1", ver=1, pad=0, sym_cnt=0, orig_sz=0, sha=b"\x00"*32):
    return struct.pack("<4sBBHQ32s", magic, ver, pad, sym_cnt, orig_sz, sha)

def ent(sym, freq):
    return struct.pack("<BQ", sym, freq)

bad = {
    "bad_magic.huf":        hdr(magic=b"HUF2"),
    "bad_version.huf":      hdr(ver=2),
    "bad_pad.huf":          hdr(pad=8),
    "bad_trunc_hdr.huf":    b"HUF1\x01\x00\x01\x00",
    "bad_symcnt_257.huf":   hdr(sym_cnt=257, orig_sz=257),
    "bad_empty_asym.huf":   hdr(sym_cnt=0, orig_sz=10),
    "bad_empty_pad.huf":    hdr(pad=1, sym_cnt=0, orig_sz=0),
    "bad_dup_sym.huf":      hdr(sym_cnt=2, orig_sz=2) + ent(65, 1) + ent(65, 1),
    "bad_unsorted.huf":     hdr(sym_cnt=2, orig_sz=2) + ent(66, 1) + ent(65, 1),
    "bad_zero_freq.huf":    hdr(sym_cnt=1, orig_sz=1) + ent(65, 0),
    "bad_overflow.huf":     hdr(sym_cnt=2, orig_sz=5) + ent(0, (1<<64)-1) + ent(1, 1),
    "bad_sum_mismatch.huf": hdr(sym_cnt=1, orig_sz=10) + ent(65, 9),
    "bad_trunc_tbl.huf":    hdr(sym_cnt=2, orig_sz=2) + ent(65, 1),
}
for name, data in bad.items():
    open(f"{w}/{name}", "wb").write(data)
PY

echo "=== 2. Happy-path round-trips (empty -> 10 MB + random) ==="
for name in empty.bin one_byte.bin single_sym.bin pad_nonzero.bin all_256.bin skewed_10m.log random_1m.bin; do
    "$BIN_ABS" compress   "$WORK/$name" "$WORK/$name.huf" >/dev/null
    "$BIN_ABS" decompress "$WORK/$name.huf" "$WORK/$name.out" >/dev/null
    "$BIN_ABS" verify     "$WORK/$name.huf" "$WORK/$name.out" >/dev/null
    cmp "$WORK/$name" "$WORK/$name.out"
    echo "  PASS round-trip: $name"
done

echo "=== 3. Error-path leak checks (early returns, non-seekable, same path) ==="
expect_fail_cleanly() {
    local rc=0
    "$@" >/dev/null 2>&1 || rc=$?
    if [[ "$rc" -ne 1 ]]; then
        echo "  FAIL (exit $rc — sanitizer or crash!): $*" >&2
        exit 1
    fi
}

expect_fail_cleanly "$BIN_ABS" compress "$WORK/does_not_exist" "$WORK/x.huf"
expect_fail_cleanly "$BIN_ABS" compress "$WORK/one_byte.bin" "$WORK/one_byte.bin"
expect_fail_cleanly "$BIN_ABS" compress "$WORK/one_byte.bin" "$WORK/no_such_dir/x.huf"
expect_fail_cleanly "$BIN_ABS" decompress "$WORK/does_not_exist" "$WORK/x.out"
expect_fail_cleanly "$BIN_ABS" verify "$WORK/does_not_exist" "$WORK/one_byte.bin"
# Non-seekable stream test (Linux; /dev/stdin is a pipe there). The
# compressor must fail cleanly (exit 1) because Pass 2 needs fseek().
if [[ -e /dev/stdin ]]; then
    rc=0
    printf "abc" | "$BIN_ABS" compress /dev/stdin "$WORK/pipe.huf" >/dev/null 2>&1 || rc=$?
    [[ "$rc" -eq 1 ]] || { echo "  FAIL pipe test (exit $rc)" >&2; exit 1; }
    echo "  PASS non-seekable input rejected cleanly"
fi

echo "=== 4. Malformed header & bitstream mutation tests ==="
for f in "$WORK"/bad_*.huf; do
    expect_fail_cleanly "$BIN_ABS" decompress "$f" "$WORK/bad.out"
    echo "  PASS rejected: $(basename "$f")"
done

python3 - "$BIN_ABS" "$WORK" <<'PY'
import random, subprocess, sys
bin_path, w = sys.argv[1], sys.argv[2]

def run_expect_rc1(args, label):
    p = subprocess.run([bin_path] + args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if p.returncode != 1:
        sys.exit(f"FAIL {label}: rc={p.returncode}")

base = open(f"{w}/pad_nonzero.bin.huf", "rb").read()
# Truncated payload
open(f"{w}/trunc_payload.huf", "wb").write(base[:-1])
run_expect_rc1(["decompress", f"{w}/trunc_payload.huf", f"{w}/o"], "trunc_payload")
# Trailing byte
open(f"{w}/trailing.huf", "wb").write(base + b"\x00")
run_expect_rc1(["decompress", f"{w}/trailing.huf", f"{w}/o"], "trailing_byte")
# Non-zero padding bit (pad_nonzero.bin has padding_bits=5, so the LSB of
# the final byte is padding and must be 0)
flipped_pad = bytearray(base)
flipped_pad[-1] ^= 0x01
open(f"{w}/dirty_pad.huf", "wb").write(flipped_pad)
run_expect_rc1(["decompress", f"{w}/dirty_pad.huf", f"{w}/o"], "dirty_padding_bit")

# 300 deterministic byte-flip fuzz runs across a multi-symbol archive
rng = random.Random(42)
seed_data = open(f"{w}/all_256.bin.huf", "rb").read()
for i in range(300):
    mut = bytearray(seed_data)
    pos = rng.randrange(len(mut))
    mut[pos] ^= rng.randrange(1, 256)
    mpath = f"{w}/mut.huf"
    open(mpath, "wb").write(mut)
    p = subprocess.run([bin_path, "decompress", mpath, f"{w}/mut.out"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # 0 (rare valid collision), 1 (clean rejection) OK; 42/43/negative = bug!
    if p.returncode not in (0, 1):
        sys.exit(f"SANITIZER/CRASH on fuzz #{i} at offset {pos}: rc={p.returncode}")
print("  PASS: truncation, trailing byte, dirty padding, and 300 byte-flip mutations")
PY

echo
echo "ALL ASAN/UBSAN STRESS TESTS PASSED!"
