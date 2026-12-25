// Package engine tests: registry/defaults, packed codes, canonical codes,
// Kraft limiting, and the 12-bit LUTs. These pin the C-parity tables: the
// canonical KAT (a=0/1, b=10/2, c=110/3, d=111/3) is the same vector the C
// test_engine.c checks.
package engine

import (
	"bytes"
	"testing"

	"huffzip/internal/bitstream"
	"huffzip/internal/huffman"
)

// TestRegistry checks registration, lookup, default preference, and
// duplicate rejection (mirrors C test_registry).
func TestRegistry(t *testing.T) {
	RegisterBuiltinEngines()
	RegisterBuiltinEngines() // idempotent

	if EngineCount() < 1 {
		t.Fatal("registry empty after builtin registration")
	}
	if FindEngine("v1") == nil {
		t.Error("FindEngine(v1) = nil, want baseline engine")
	}
	if FindEngine("v2") == nil {
		t.Error("FindEngine(v2) = nil, want optimized engine")
	}
	if FindEngine("nope") != nil {
		t.Error("FindEngine(nope) != nil, want nil")
	}
	if FindEngine("") != nil {
		t.Error("FindEngine(\"\") != nil, want nil")
	}
	if DefaultEngine() == nil {
		t.Fatal("DefaultEngine() = nil")
	}
	// Default prefers v3 when registered (it is, in the default build).
	if e := DefaultEngine(); e != nil && FindEngine("v3") != nil && e.Name != "v3" {
		t.Errorf("DefaultEngine() = %q, want v3", e.Name)
	}
	if EngineAt(0) == nil {
		t.Error("EngineAt(0) = nil")
	}
	if EngineAt(9999) != nil {
		t.Error("EngineAt(9999) != nil, want nil")
	}

	before := EngineCount()
	if RegisterEngine(EngineAt(0)) {
		t.Error("duplicate registration accepted, want rejection")
	}
	if EngineCount() != before {
		t.Errorf("count changed after duplicate: %d → %d", before, EngineCount())
	}
	if RegisterEngine(nil) {
		t.Error("nil registration accepted, want rejection")
	}
}

// TestBestEngineForFormat checks newest-compatible selection.
func TestBestEngineForFormat(t *testing.T) {
	RegisterBuiltinEngines()
	// HUF1: newest registered speaking HUF1 is v2 (in the default build).
	if e := BestEngineForFormat(1); e == nil || e.FormatVersion != 1 {
		t.Errorf("BestEngineForFormat(HUF1) = %v, want a HUF1 engine", e)
	}
	if e := BestEngineForFormat(2); e != nil && e.FormatVersion != 2 {
		t.Errorf("BestEngineForFormat(HUF2) = %v, want HUF2 engine or nil", e)
	}
	if e := FormatNameByte(1); e != "HUF1" {
		t.Errorf("FormatNameByte(1) = %q, want HUF1", e)
	}
}

// FormatNameByte is a test-local alias shim (the header package owns the
// canonical FormatName; engine tests use it via the engine constant).
func FormatNameByte(fmt byte) string {
	switch fmt {
	case 1:
		return "HUF1"
	case 2:
		return "HUF2"
	default:
		return "UNKNOWN"
	}
}

// TestFastMatchesSlow checks packed FastCodes equal bit-by-bit HuffmanCodes
// for every symbol of a small tree (mirrors C fast_matches_slow).
func TestFastMatchesSlow(t *testing.T) {
	var freq [huffman.MaxSymbols]uint64
	freq['a'] = 2
	freq['b'] = 2
	freq['c'] = 1
	root := huffman.Build(&freq)
	if root == nil {
		t.Fatal("Build returned nil root")
	}
	fast, _ := BuildFastCodes(root)
	slow := huffman.GenerateCodes(root)
	for s := 0; s < huffman.MaxSymbols; s++ {
		if slow[s].Length == 0 {
			if fast[s].Length != 0 {
				t.Errorf("symbol %d: fast len %d, want 0 (absent)", s, fast[s].Length)
			}
			continue
		}
		if slow[s].Length > 64 {
			if fast[s].Length != 0 {
				t.Errorf("symbol %d: fast len %d, want 0 (slow-only marker)", s, fast[s].Length)
			}
			continue
		}
		if fast[s].Length != uint8(slow[s].Length) {
			t.Errorf("symbol %d: fast len %d, want %d", s, fast[s].Length, slow[s].Length)
			continue
		}
		var want uint64
		for b := uint16(0); b < slow[s].Length; b++ {
			want = (want << 1) | uint64(slow[s].Bits[b])
		}
		if fast[s].Bits != want {
			t.Errorf("symbol %d: fast bits %#x, want %#x", s, fast[s].Bits, want)
		}
	}

	// Nil safety: zero table, maxLen 0.
	empty, maxLen := BuildFastCodes(nil)
	if maxLen != 0 {
		t.Errorf("BuildFastCodes(nil) maxLen = %d, want 0", maxLen)
	}
	_ = empty
	if lut := FillLUT(nil); lut[0].Len != 0 || lut[LutSize-1].Len != 0 {
		t.Error("FillLUT(nil) not zeroed")
	}
}

// TestFlatTreeAndLUT checks the flat tree shape and a fully-populated LUT
// for a shallow tree (mirrors C test_fast_tables).
func TestFlatTreeAndLUT(t *testing.T) {
	var freq [huffman.MaxSymbols]uint64
	freq['a'] = 2
	freq['b'] = 2
	freq['c'] = 1
	root := huffman.Build(&freq)

	flat := BuildFlatTree(root)
	if flat[0].IsLeaf != 0 {
		t.Error("flat root is a leaf, want internal")
	}
	leaves := 0
	for i := 0; i < huffman.MaxTreeNodes; i++ {
		if flat[i].IsLeaf != 0 {
			leaves++
		}
	}
	if leaves != 3 {
		t.Errorf("flat leaves = %d, want 3", leaves)
	}

	lut := FillLUT(root)
	for i := 0; i < LutSize; i++ {
		if lut[i].Len == 0 || lut[i].Len > LutBits {
			t.Errorf("LUT[%d].Len = %d, want 1..12 (fully populated)", i, lut[i].Len)
			break
		}
		if lut[i].Symbol != 'a' && lut[i].Symbol != 'b' && lut[i].Symbol != 'c' {
			t.Errorf("LUT[%d].Symbol = %q, want a/b/c", i, lut[i].Symbol)
			break
		}
	}
}

// TestBitstream64RoundTrip checks the 64-bit writer/reader round-trip
// including clean-EOF accounting (mirrors C test_bitstream64).
func TestBitstream64RoundTrip(t *testing.T) {
	var buf bytes.Buffer
	w := bitstream.NewWriter64(&buf)
	type code struct {
		bits   uint64
		length uint32
	}
	codes := []code{
		{^uint64(0), 64}, // word-aligned 64-bit code first
		{1, 1},
		{0x55, 7},
		{0, 3},
	}
	for _, c := range codes {
		if err := w.WriteBits(c.bits, c.length); err != nil {
			t.Fatalf("WriteBits(%#x,%d): %v", c.bits, c.length, err)
		}
	}
	pad, err := w.Flush()
	if err != nil {
		t.Fatalf("Flush: %v", err)
	}
	if pad != 5 {
		t.Errorf("pad = %d, want 5 (75 bits → 10 bytes)", pad)
	}
	if buf.Len() != 10 {
		t.Errorf("wrote %d bytes, want 10", buf.Len())
	}

	r := bitstream.NewReader64(bytes.NewReader(buf.Bytes()))
	for k, c := range codes {
		for r.BitsAvail() < c.length && !r.IsEOF() {
			r.Refill()
		}
		if r.BitsAvail() < c.length {
			t.Fatalf("code %d: bits_avail = %d, want >= %d", k, r.BitsAvail(), c.length)
		}
		var got uint64
		if c.length >= 64 {
			got = r.Peek()
		} else {
			got = r.Peek() >> (64 - c.length)
		}
		if got != c.bits {
			t.Errorf("code %d: got %#x, want %#x", k, got, c.bits)
		}
		r.Consume(c.length)
	}
	if err := r.VerifyCleanEOF64(pad); err != nil {
		t.Errorf("VerifyCleanEOF64(%d) = %v, want nil", pad, err)
	}
}

// TestBitstream64RejectsBadLength checks the WriteBits length guard.
func TestBitstream64RejectsBadLength(t *testing.T) {
	var buf bytes.Buffer
	w := bitstream.NewWriter64(&buf)
	if err := w.WriteBits(0, 0); err == nil {
		t.Error("WriteBits len 0 accepted, want error")
	}
	if err := w.WriteBits(0, 65); err == nil {
		t.Error("WriteBits len 65 accepted, want error")
	}
}

// TestCanonicalKAT checks the canonical assignment known-answer vector:
// lengths a=1,b=2,c=3,d=3 → codes a=0/1, b=10b/2, c=110b/3, d=111/3, plus
// the LUT prefix slots (mirrors C test_canonical).
func TestCanonicalKAT(t *testing.T) {
	var lengths [huffman.MaxSymbols]uint8
	lengths['a'] = 1
	lengths['b'] = 2
	lengths['c'] = 3
	lengths['d'] = 3

	canon, fast := BuildCanonicalTable(&lengths)
	if fast['a'].Bits != 0 || fast['a'].Length != 1 {
		t.Errorf("canon a = %d/%d, want 0/1", fast['a'].Bits, fast['a'].Length)
	}
	if fast['b'].Bits != 2 || fast['b'].Length != 2 {
		t.Errorf("canon b = %d/%d, want 2/2 (10b)", fast['b'].Bits, fast['b'].Length)
	}
	if fast['c'].Bits != 6 || fast['c'].Length != 3 {
		t.Errorf("canon c = %d/%d, want 6/3 (110b)", fast['c'].Bits, fast['c'].Length)
	}
	if fast['d'].Bits != 7 || fast['d'].Length != 3 {
		t.Errorf("canon d = %d/%d, want 7/3 (111b)", fast['d'].Bits, fast['d'].Length)
	}
	if canon.MaxLen != 3 || canon.BlCount[1] != 1 || canon.BlCount[3] != 2 {
		t.Errorf("canon counts wrong: maxLen=%d bl1=%d bl3=%d", canon.MaxLen, canon.BlCount[1], canon.BlCount[3])
	}

	lut := FillCanonicalLUT(&canon)
	checks := []struct {
		idx uint32
		sym byte
		l   uint8
	}{
		{0x000, 'a', 1},
		{0x800, 'b', 2},
		{0xC00, 'c', 3},
		{0xE00, 'd', 3},
	}
	for _, c := range checks {
		if lut[c.idx].Symbol != c.sym || lut[c.idx].Len != c.l {
			t.Errorf("LUT[%#x] = %q/%d, want %q/%d", c.idx, lut[c.idx].Symbol, lut[c.idx].Len, c.sym, c.l)
		}
	}
}

// TestKraftLimiting checks that over-deep lengths clamp to 56 with exact
// Kraft equality restored (mirrors the C limiting test).
func TestKraftLimiting(t *testing.T) {
	var deep [huffman.MaxSymbols]uint16
	var freq [huffman.MaxSymbols]uint64
	for s := 0; s < 40; s++ {
		deep[65+s] = uint16(70 - s) // many > 56
		shift := 39 - s
		if s >= 39 {
			shift = 0
		}
		freq[65+s] = uint64(1) << uint(shift)
	}
	huffman.LimitCodeLengths(&deep, &freq, 56)

	kraft := uint64(0)
	for s := 0; s < huffman.MaxSymbols; s++ {
		if deep[s] > 0 {
			if deep[s] > 56 {
				t.Errorf("symbol %d length %d > 56 after limiting", s, deep[s])
			}
			kraft += uint64(1) << (56 - uint(deep[s]))
		}
	}
	if kraft != uint64(1)<<56 {
		t.Errorf("Kraft sum = %d, want %d (2^56)", kraft, uint64(1)<<56)
	}
}
