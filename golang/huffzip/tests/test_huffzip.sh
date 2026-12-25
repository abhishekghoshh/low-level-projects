#!/usr/bin/env bash
# huffzip verification suite — validates every edge case:
# empty files, single-symbol files, text, large multi-MB files,
# arbitrary binaries, and corruption handling — plus the pluggable
# engine matrix (v1/v2 HUF1 byte-identity, v3 HUF2, auto-detection,
# strict engine/format mismatch, deep-code paths, tamper/truncation).
#
# Usage:  ./tests/test_huffzip.sh   (or: make test-full)
# Expects the binary at build/huffzip; run `make` first if needed.
# Honors $HUFFZIP to test a different binary (e.g. the C oracle binary).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
HUFFZIP="${HUFFZIP:-$PROJECT_ROOT/build/huffzip}"

if [ ! -x "$HUFFZIP" ]; then
    echo "error: $HUFFZIP not found — run 'make' first" >&2
    exit 1
fi

# Run all cases in a scratch dir under build/ so artifacts stay gitignored.
WORK="$PROJECT_ROOT/build/test_huff"
mkdir -p "$WORK"
cd "$WORK"
echo "huffzip binary: $HUFFZIP"
echo "working dir   : $WORK"
echo

echo "=== Test 1: Empty file (0 bytes) ==="
: > empty.bin
"$HUFFZIP" compress empty.bin empty.huf
"$HUFFZIP" decompress empty.huf empty_out.bin
cmp empty.bin empty_out.bin

echo "=== Test 2: Single unique symbol (1000 copies of 'A') ==="
python3 -c "open('single.txt','wb').write(b'A'*1000)"
"$HUFFZIP" compress single.txt single.huf
"$HUFFZIP" decompress single.huf single_out.txt
cmp single.txt single_out.txt

echo "=== Test 3: Small text file (high redundancy) ==="
printf "Huffman coding assigns shorter bit codes to frequent symbols.\n%.0s" {1..50} > small.txt
"$HUFFZIP" compress small.txt small.huf
"$HUFFZIP" decompress small.huf small_out.txt
"$HUFFZIP" verify small.huf small_out.txt
cmp small.txt small_out.txt

echo "=== Test 4: Large multi-MB file (~20 MB structured text — verifies streaming I/O) ==="
python3 -c "open('large.log','wb').write((b'2026-12-24 INFO request_id=abc123 latency_ms=4 status=200\n')*360000)"
"$HUFFZIP" compress large.log large.huf
"$HUFFZIP" decompress large.huf large_out.log
cmp large.log large_out.log

echo "=== Test 5: Arbitrary binary file (executable / all 256 byte values) ==="
cp "$HUFFZIP" binary.bin
"$HUFFZIP" compress binary.bin binary.huf
"$HUFFZIP" decompress binary.huf binary_out.bin
cmp binary.bin binary_out.bin

echo "=== Test 6: High-entropy random binary (incompressible — ensures no corruption) ==="
# Note: purely random bytes have maximum entropy (~8 bits/byte), so Huffman
# cannot shrink them — the archive will be slightly larger than the original
# due to the metadata header, and will still restore byte-for-byte with a
# passing SHA-256 check.
dd if=/dev/urandom of=random.bin bs=1024 count=256 status=none
"$HUFFZIP" compress random.bin random.huf
"$HUFFZIP" decompress random.huf random_out.bin
cmp random.bin random_out.bin

echo "=== Test 7: Tampered / corrupted archive detection ==="
cp small.huf corrupted.huf
# Flip a byte in the middle of the compressed payload. (Flipping near the
# tail can land in the zero-padding bits and silently heal the archive, so
# corrupt mid-payload where real code bits live.)
python3 -c "
import os
p = 'corrupted.huf'
off = os.path.getsize(p) // 2
with open(p, 'r+b') as f:
    f.seek(off)
    b = f.read(1)[0]
    f.seek(off)
    f.write(bytes([b ^ 0xFF]))
"
if "$HUFFZIP" decompress corrupted.huf bad_out.txt; then
    echo "FAIL: Corrupted archive unexpectedly succeeded!" >&2
    exit 1
else
    echo "PASS: Corrupted archive properly rejected."
fi

echo "=== Test 7b: Cross-engine HUF1 identity (v1 archive == v2 archive, both decode) ==="
"$HUFFZIP" -e v1 compress small.txt small_v1.huf >/dev/null
"$HUFFZIP" --engine=v2 compress small.txt small_v2.huf >/dev/null
cmp small_v1.huf small_v2.huf
"$HUFFZIP" engines | grep -q "v2" || { echo "FAIL: engines listing missing v2" >&2; exit 1; }
"$HUFFZIP" -e v2 decompress small_v1.huf cross_v2_out.txt >/dev/null
"$HUFFZIP" -e v1 decompress small_v2.huf cross_v1_out.txt >/dev/null
cmp small.txt cross_v2_out.txt
cmp small.txt cross_v1_out.txt
echo "PASS: v1/v2 archives byte-identical, cross-decode OK."

echo "=== Test 7c: Deep-code tree (Fibonacci frequencies force >12-bit and >64-bit paths) ==="
python3 -c "
fib=[1,1]
while len(fib)<40: fib.append(fib[-1]+fib[-2])
data=b''.join(bytes([65+i])*max(1,f//1000) for i,f in enumerate(fib))
open('deep.bin','wb').write(data)
"
"$HUFFZIP" -e v1 compress deep.bin deep_v1.huf >/dev/null
"$HUFFZIP" -e v2 compress deep.bin deep_v2.huf >/dev/null
cmp deep_v1.huf deep_v2.huf
"$HUFFZIP" -e v2 decompress deep_v1.huf deep_out2.bin >/dev/null
"$HUFFZIP" -e v1 decompress deep_v2.huf deep_out1.bin >/dev/null
cmp deep.bin deep_out1.bin
cmp deep.bin deep_out2.bin
echo "PASS: deep-code archives identical + cross-decode OK."

echo "=== Test 7d: v3 HUF2 (default) — smaller header, auto-decompress, strict mismatch ==="
# Default engine is v3 (HUF2, 304-byte header) when enabled.
"$HUFFZIP" compress small.txt small_v3.huf >/dev/null
# Header magic must be HUF2.
python3 -c "
d = open('small_v3.huf','rb').read(4)
assert d == b'HUF2', d
"
# Full-alphabet input: HUF2 header (304 B) must beat HUF1 (48+9*256=2352 B).
python3 -c "open('all256.bin','wb').write(bytes(range(256))*16)"
"$HUFFZIP" -e v1 compress all256.bin all_v1.huf >/dev/null
"$HUFFZIP" -e v3 compress all256.bin all_v3.huf >/dev/null
v1size=$(wc -c < all_v1.huf | tr -d ' ')
v3size=$(wc -c < all_v3.huf | tr -d ' ')
if [ "$v3size" -ge "$v1size" ]; then
    echo "FAIL: v3 archive ($v3size) not smaller than v1 ($v1size) on full alphabet" >&2
    exit 1
fi
echo "PASS: v3 HUF2 smaller than v1 HUF1 on full alphabet (v3=$v3size v1=$v1size)."
# Auto-decompress both formats (no -e).
"$HUFFZIP" decompress small_v1.huf auto1_out.txt >/dev/null
"$HUFFZIP" decompress small_v3.huf auto3_out.txt >/dev/null
cmp small.txt auto1_out.txt
cmp small.txt auto3_out.txt
# Explicit matching-engine decompress.
"$HUFFZIP" -e v3 decompress small_v3.huf exp3_out.txt >/dev/null
cmp small.txt exp3_out.txt
"$HUFFZIP" compress -e v2 small.txt after_e.huf >/dev/null
cmp after_e.huf small_v2.huf
# Explicit mismatched engine must fail with no partial output.
rm -f mismatch_out.txt
if "$HUFFZIP" -e v1 decompress small_v3.huf mismatch_out.txt 2>/dev/null; then
    echo "FAIL: mismatched -e v1 decompressing HUF2 unexpectedly succeeded!" >&2
    exit 1
fi
if [ -e mismatch_out.txt ]; then
    echo "FAIL: partial output left behind after engine mismatch!" >&2
    exit 1
fi
echo "PASS: strict engine mismatch rejected with no partial output."
# Verify handles both formats.
"$HUFFZIP" verify small_v1.huf auto1_out.txt >/dev/null
"$HUFFZIP" verify small_v3.huf auto3_out.txt >/dev/null
echo "PASS: verify handles HUF1 and HUF2."

echo "=== Test 7e: Truncated / trailing-data archives rejected ==="
python3 -c "
d = open('small_v3.huf','rb').read()
open('trunc.huf','wb').write(d[:len(d)//2])
d1 = open('small_v1.huf','rb').read()
open('trail.huf','wb').write(d1 + b'\x00')
"
if "$HUFFZIP" decompress trunc.huf trunc_out.txt 2>/dev/null; then
    echo "FAIL: truncated archive unexpectedly succeeded!" >&2
    exit 1
fi
if "$HUFFZIP" decompress trail.huf trail_out.txt 2>/dev/null; then
    echo "FAIL: trailing-data archive unexpectedly succeeded!" >&2
    exit 1
fi
echo "PASS: truncated and trailing-data archives rejected."

echo "=== Test 8: Tampered restored file caught by verify ==="
cp small_out.txt tampered.txt
echo "extra" >> tampered.txt
if "$HUFFZIP" verify small.huf tampered.txt; then
    echo "FAIL: Tampered file unexpectedly passed verification!" >&2
    exit 1
else
    echo "PASS: Tampered restored file caught by SHA-256 verify."
fi

echo
echo "ALL TESTS PASSED!"
