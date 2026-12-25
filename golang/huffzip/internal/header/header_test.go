package header

import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"errors"
	"testing"

	"huffzip/internal/huffman"
)

// sampleHeader builds a valid small header: symbols 'a'(2), 'b'(3), size 5.
func sampleHeader() *Header {
	h := &Header{
		Version:       Version,
		FormatVersion: FmtHUF1,
		PaddingBits:   3,
		SymbolCount:   2,
		OriginalSize:  5,
	}
	h.Freq['a'] = 2
	h.Freq['b'] = 3
	h.SHA256 = sha256.Sum256([]byte("aabbb"))
	return h
}

// serialize renders hdr to bytes via Write (for round-trip/mutation tests).
func serialize(t *testing.T, hdr *Header) []byte {
	t.Helper()
	var buf bytes.Buffer
	bw := bufio.NewWriter(&buf)
	if err := Write(bw, hdr); err != nil {
		t.Fatalf("Write: %v", err)
	}
	if err := bw.Flush(); err != nil {
		t.Fatalf("flush: %v", err)
	}
	return buf.Bytes()
}

// TestWriteReadRoundTrip checks that a written header parses back to the
// identical struct.
func TestWriteReadRoundTrip(t *testing.T) {
	hdr := sampleHeader()
	data := serialize(t, hdr)
	if len(data) != FixedSize+2*9 {
		t.Fatalf("serialized %d bytes, want %d", len(data), FixedSize+2*9)
	}
	got, err := Read(bufio.NewReader(bytes.NewReader(data)))
	if err != nil {
		t.Fatalf("Read: %v", err)
	}
	if got.Version != hdr.Version || got.PaddingBits != hdr.PaddingBits ||
		got.SymbolCount != hdr.SymbolCount || got.OriginalSize != hdr.OriginalSize ||
		got.SHA256 != hdr.SHA256 {
		t.Errorf("round-trip mismatch:\n got %+v\nwant %+v", got, hdr)
	}
	if got.Freq != hdr.Freq {
		t.Errorf("freq mismatch: got %v, want %v", got.Freq, hdr.Freq)
	}
}

// TestWriteByteLayout pins the exact on-disk byte layout of the fixed
// header (offsets 0..47) so format drift fails loudly.
func TestWriteByteLayout(t *testing.T) {
	hdr := sampleHeader()
	data := serialize(t, hdr)
	if string(data[0:4]) != "HUF1" {
		t.Errorf("magic = %q, want HUF1", data[0:4])
	}
	if data[4] != 1 {
		t.Errorf("version = %d, want 1", data[4])
	}
	if data[5] != 3 {
		t.Errorf("padding_bits = %d, want 3", data[5])
	}
	if data[6] != 2 || data[7] != 0 {
		t.Errorf("symbol_count LE = [%d %d], want [2 0]", data[6], data[7])
	}
	// original_size = 5 as u64 LE.
	for i := 0; i < 8; i++ {
		want := byte(0)
		if i == 0 {
			want = 5
		}
		if data[8+i] != want {
			t.Errorf("original_size byte %d = %d, want %d", i, data[8+i], want)
		}
	}
	if !bytes.Equal(data[16:48], hdr.SHA256[:]) {
		t.Errorf("sha256 field mismatch")
	}
	// Freq entries ascending: 'a' -> 2, 'b' -> 3.
	if data[48] != 'a' {
		t.Errorf("entry0 symbol = %d, want 'a'", data[48])
	}
	if data[49] != 2 {
		t.Errorf("entry0 freq low byte = %d, want 2", data[49])
	}
	if data[57] != 'b' {
		t.Errorf("entry1 symbol = %d, want 'b'", data[57])
	}
	if data[58] != 3 {
		t.Errorf("entry1 freq low byte = %d, want 3", data[58])
	}
}

// TestEmptyHeaderRoundTrip checks the empty-file header: count 0, size 0,
// pad 0, no freq entries, SHA-256 of empty input.
func TestEmptyHeaderRoundTrip(t *testing.T) {
	hdr := &Header{
		Version:       Version,
		FormatVersion: FmtHUF1,
		PaddingBits:   0,
		SymbolCount:   0,
		OriginalSize:  0,
		SHA256:        sha256.Sum256(nil),
	}
	data := serialize(t, hdr)
	if len(data) != FixedSize {
		t.Fatalf("empty header serialized %d bytes, want %d", len(data), FixedSize)
	}
	got, err := Read(bufio.NewReader(bytes.NewReader(data)))
	if err != nil {
		t.Fatalf("Read(empty): %v", err)
	}
	if got.SymbolCount != 0 || got.OriginalSize != 0 || got.PaddingBits != 0 {
		t.Errorf("empty round-trip mismatch: %+v", got)
	}
	if got.SHA256 != hdr.SHA256 {
		t.Errorf("empty sha mismatch")
	}
}

// TestReadRejections mutates a valid header in every way the strict
// validator must reject; each must fail with an ErrInvalidArchive wrap.
func TestReadRejections(t *testing.T) {
	valid := serialize(t, sampleHeader())

	cases := []struct {
		name   string
		mutate func([]byte) []byte
	}{
		{"truncated fixed header (<48B)", func(b []byte) []byte { return b[:47] }},
		{"empty input", func(b []byte) []byte { return b[:0] }},
		{"bad magic", func(b []byte) []byte { b[0] = 'X'; return b }},
		{"bad version", func(b []byte) []byte { b[4] = 2; return b }},
		{"version zero", func(b []byte) []byte { b[4] = 0; return b }},
		{"padding > 7", func(b []byte) []byte { b[5] = 8; return b }},
		{"symbol_count > 256", func(b []byte) []byte { b[6] = 0x01; b[7] = 0x01; return b }}, // 257
		{"count zero but size nonzero", func(b []byte) []byte { b[6] = 0; b[7] = 0; return b }},
		{"count nonzero but size zero", func(b []byte) []byte {
			for i := 8; i < 16; i++ {
				b[i] = 0
			}
			return b
		}},
		{"empty file with padding", func(b []byte) []byte {
			b[5] = 1
			// zero count+size to make it the "empty with pad" case
			b[6], b[7] = 0, 0
			for i := 8; i < 16; i++ {
				b[i] = 0
			}
			return b
		}},
		{"truncated freq table", func(b []byte) []byte { return b[:FixedSize+5] }},
		{"duplicate symbol", func(b []byte) []byte { b[57] = 'a'; return b }},
		{"unsorted symbols", func(b []byte) []byte { b[48], b[57] = b[57], b[48]; return b }},
		{"zero frequency", func(b []byte) []byte {
			for i := 49; i < 57; i++ {
				b[i] = 0
			}
			// keep sum consistent? No: zero-freq must be rejected on its own;
			// bumping the other freq is unnecessary since zero-check fires first
			// (order: ascending, then zero). Entry 'b' freq 3 -> adjust size too.
			return b
		}},
		{"freq sum mismatch", func(b []byte) []byte { b[49] = 99; return b }},
		{"freq sum overflow", func(b []byte) []byte {
			// entry0 freq = 2^64-1, entry1 freq = 3 -> running sum overflows.
			for i := 49; i < 57; i++ {
				b[i] = 0xFF
			}
			return b
		}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			data := tc.mutate(append([]byte(nil), valid...))
			_, err := Read(bufio.NewReader(bytes.NewReader(data)))
			if err == nil {
				t.Fatalf("Read accepted %s; want rejection", tc.name)
			}
			if !errors.Is(err, ErrInvalidArchive) {
				t.Errorf("Read(%s) err = %v, want ErrInvalidArchive wrap", tc.name, err)
			}
		})
	}
}

// TestReadCountTooFewEntries checks a header claiming 3 symbols but carrying
// only 2 entries is rejected as truncated.
func TestReadCountTooFewEntries(t *testing.T) {
	data := serialize(t, sampleHeader())
	data[6] = 3 // claim 3 symbols, only 2 entries follow
	if _, err := Read(bufio.NewReader(bytes.NewReader(data))); err == nil {
		t.Error("Read accepted count=3 with 2 entries, want rejection")
	}
}

// TestReadAllSymbolsHeader checks a full 256-symbol header round-trips.
func TestReadAllSymbolsHeader(t *testing.T) {
	hdr := &Header{
		Version:       Version,
		FormatVersion: FmtHUF1,
		PaddingBits:   0,
		SymbolCount:   huffman.MaxSymbols,
		OriginalSize:  0,
	}
	var total uint64
	for s := 0; s < huffman.MaxSymbols; s++ {
		hdr.Freq[s] = uint64(s + 1)
		total += uint64(s + 1)
	}
	hdr.OriginalSize = total
	hdr.SHA256 = sha256.Sum256([]byte("all symbols"))

	data := serialize(t, hdr)
	if len(data) != FixedSize+9*huffman.MaxSymbols {
		t.Fatalf("256-symbol header = %d bytes, want %d", len(data), FixedSize+9*huffman.MaxSymbols)
	}
	got, err := Read(bufio.NewReader(bytes.NewReader(data)))
	if err != nil {
		t.Fatalf("Read(256 symbols): %v", err)
	}
	if got.Freq != hdr.Freq || got.OriginalSize != hdr.OriginalSize {
		t.Errorf("256-symbol round-trip mismatch")
	}
}

// TestHUF2HeaderRoundTrip checks the HUF2 (canonical) header: 304 bytes,
// dense code_lengths table, and exact round-trip.
func TestHUF2HeaderRoundTrip(t *testing.T) {
	hdr := sampleHUF2Header()
	data := serialize(t, hdr)
	if len(data) != 304 {
		t.Fatalf("HUF2 header = %d bytes, want 304", len(data))
	}
	if got := ByteSize(hdr); got != 304 {
		t.Errorf("ByteSize(HUF2) = %d, want 304", got)
	}
	got, err := Read(bufio.NewReader(bytes.NewReader(data)))
	if err != nil {
		t.Fatalf("Read(HUF2): %v", err)
	}
	if got.FormatVersion != FmtHUF2 || got.Version != FmtHUF2 {
		t.Errorf("version round-trip = fmt %d ver %d, want 2/2", got.FormatVersion, got.Version)
	}
	if got.CodeLengths != hdr.CodeLengths {
		t.Errorf("code_lengths round-trip mismatch")
	}
	if got.SymbolCount != hdr.SymbolCount || got.OriginalSize != hdr.OriginalSize || got.SHA256 != hdr.SHA256 {
		t.Errorf("HUF2 fields mismatch: %+v", got)
	}
}

// TestHUF2EmptyHeader checks the empty-file HUF2 header: 48 bytes, no
// code-length table.
func TestHUF2EmptyHeader(t *testing.T) {
	hdr := &Header{
		FormatVersion: FmtHUF2,
		Version:       FmtHUF2,
		SymbolCount:   0,
		OriginalSize:  0,
		SHA256:        sha256.Sum256(nil),
	}
	data := serialize(t, hdr)
	if len(data) != FixedSize {
		t.Fatalf("empty HUF2 header = %d bytes, want %d", len(data), FixedSize)
	}
	if got := ByteSize(hdr); got != FixedSize {
		t.Errorf("ByteSize(empty HUF2) = %d, want %d", got, FixedSize)
	}
	got, err := Read(bufio.NewReader(bytes.NewReader(data)))
	if err != nil {
		t.Fatalf("Read(empty HUF2): %v", err)
	}
	if got.FormatVersion != FmtHUF2 || got.SymbolCount != 0 {
		t.Errorf("empty HUF2 round-trip mismatch: %+v", got)
	}
}

// sampleHUF2Header builds a valid HUF2 header: a/b/c/d lengths 2/2/2/2,
// size 5.
func sampleHUF2Header() *Header {
	hdr := &Header{
		FormatVersion: FmtHUF2,
		Version:       FmtHUF2,
		PaddingBits:   2,
		SymbolCount:   4,
		OriginalSize:  5,
	}
	hdr.CodeLengths['a'] = 2
	hdr.CodeLengths['b'] = 2
	hdr.CodeLengths['c'] = 2
	hdr.CodeLengths['d'] = 2
	hdr.SHA256 = sha256.Sum256([]byte("aabbb"))
	return hdr
}

// TestHUF2Rejections mutates HUF2 headers in every way the strict
// validator must reject, including incomplete/over-subscribed Kraft.
func TestHUF2Rejections(t *testing.T) {
	valid := serialize(t, sampleHUF2Header())

	cases := []struct {
		name   string
		mutate func([]byte) []byte
	}{
		{"magic/version mismatch", func(b []byte) []byte { b[4] = 1; return b }},
		{"length exceeds 56", func(b []byte) []byte { b[FixedSize+'a'] = 57; return b }},
		{"active count != symbol_count", func(b []byte) []byte {
			b[6] = 3 // claim 3, table has 4 active
			return b
		}},
		{"incomplete Kraft (a=1,b=2 only)", func(b []byte) []byte {
			c := append([]byte(nil), b...)
			for i := range c[FixedSize:] {
				c[FixedSize+i] = 0
			}
			c[FixedSize+'a'] = 1
			c[FixedSize+'b'] = 2
			c[6] = 2
			return c
		}},
		{"over-subscribed Kraft", func(b []byte) []byte {
			c := append([]byte(nil), b...)
			c[FixedSize+'a'] = 1
			c[FixedSize+'b'] = 1
			c[FixedSize+'c'] = 1
			// a=1,b=1,c=1 already over-subscribes (sum 3/2 > 1)
			return c
		}},
		{"single-symbol length != 1", func(b []byte) []byte {
			c := append([]byte(nil), b...)
			for i := range c[FixedSize:] {
				c[FixedSize+i] = 0
			}
			c[FixedSize+'a'] = 3
			c[6] = 1
			return c
		}},
		{"truncated code-length table", func(b []byte) []byte { return b[:FixedSize+100] }},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			data := tc.mutate(append([]byte(nil), valid...))
			_, err := Read(bufio.NewReader(bytes.NewReader(data)))
			if err == nil {
				t.Fatalf("Read accepted %s; want rejection", tc.name)
			}
			if !errors.Is(err, ErrInvalidArchive) {
				t.Errorf("Read(%s) err = %v, want ErrInvalidArchive wrap", tc.name, err)
			}
		})
	}
}

// TestPrepareHeaderHUF2 checks that PrepareHeader derives HUF2 code
// lengths from tree depths and that a single-symbol file gets length 1.
func TestPrepareHeaderHUF2(t *testing.T) {
	// a=5,b=2,c=1,d=1 → depths must form a complete tree.
	var freq [huffman.MaxSymbols]uint64
	freq['a'] = 5
	freq['b'] = 2
	freq['c'] = 1
	freq['d'] = 1
	hdr := &Header{FormatVersion: FmtHUF2, OriginalSize: 9, SymbolCount: 4, Freq: freq}
	root := huffman.Build(&freq)
	if _, err := PrepareHeader(hdr, root); err != nil {
		t.Fatalf("PrepareHeader: %v", err)
	}
	if hdr.CodeLengths['a'] == 0 || hdr.CodeLengths['b'] == 0 || hdr.CodeLengths['c'] == 0 || hdr.CodeLengths['d'] == 0 {
		t.Errorf("HUF2 lengths missing: %v", hdr.CodeLengths['a':'d'+1])
	}
	// Exact Kraft equality (≥2 symbols).
	target := uint64(1) << MaxCodeBits
	var kraft uint64
	for s := 0; s < huffman.MaxSymbols; s++ {
		if hdr.CodeLengths[s] > 0 {
			kraft += uint64(1) << (MaxCodeBits - hdr.CodeLengths[s])
		}
	}
	if kraft != target {
		t.Errorf("Kraft sum = %d, want %d", kraft, target)
	}

	// Single symbol → length 1.
	var freq1 [huffman.MaxSymbols]uint64
	freq1['A'] = 1000
	hdr1 := &Header{FormatVersion: FmtHUF2, OriginalSize: 1000, SymbolCount: 1, Freq: freq1}
	if _, err := PrepareHeader(hdr1, huffman.Build(&freq1)); err != nil {
		t.Fatalf("PrepareHeader(single): %v", err)
	}
	if hdr1.CodeLengths['A'] != 1 {
		t.Errorf("single-symbol length = %d, want 1", hdr1.CodeLengths['A'])
	}
}
