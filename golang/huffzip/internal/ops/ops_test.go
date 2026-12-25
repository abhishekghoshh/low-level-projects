package ops

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"testing"

	"huffzip/internal/engine"
	"huffzip/internal/header"
)

// writeFixture writes data to a fresh file inside dir and returns its path.
func writeFixture(t *testing.T, dir, name string, data []byte) string {
	t.Helper()
	path := filepath.Join(dir, name)
	if err := os.WriteFile(path, data, 0o644); err != nil {
		t.Fatalf("write fixture %s: %v", name, err)
	}
	return path
}

// fileExists reports whether path exists (used to assert partial-output
// removal after failures).
func fileExists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

// assertRoundTrip runs compress -> decompress -> verify and byte-compares
// the restored file against the original.
func assertRoundTrip(t *testing.T, dir, tag string, data []byte) {
	t.Helper()
	src := writeFixture(t, dir, tag+".bin", data)
	arc := filepath.Join(dir, tag+".huf")
	out := filepath.Join(dir, tag+".out")

	if err := CompressFile(src, arc); err != nil {
		t.Fatalf("%s: CompressFile: %v", tag, err)
	}
	if err := DecompressFile(arc, out); err != nil {
		t.Fatalf("%s: DecompressFile: %v", tag, err)
	}
	got, err := os.ReadFile(out)
	if err != nil {
		t.Fatalf("%s: read restored: %v", tag, err)
	}
	if !bytes.Equal(got, data) {
		t.Errorf("%s: restored %d bytes differ from original %d bytes", tag, len(got), len(data))
	}
	if err := VerifyDecompressedFile(arc, out); err != nil {
		t.Errorf("%s: VerifyDecompressedFile: %v", tag, err)
	}
}

// TestRoundTripText checks a redundant text payload end-to-end (and that
// compression actually shrinks it).
func TestRoundTripText(t *testing.T) {
	dir := t.TempDir()
	data := bytes.Repeat([]byte("Huffman coding assigns shorter bit codes to frequent symbols.\n"), 50)
	assertRoundTrip(t, dir, "text", data)

	arcInfo, err := os.Stat(filepath.Join(dir, "text.huf"))
	if err != nil {
		t.Fatalf("stat archive: %v", err)
	}
	if arcInfo.Size() >= int64(len(data)) {
		t.Errorf("archive (%d) not smaller than input (%d) for redundant text", arcInfo.Size(), len(data))
	}
}

// TestRoundTripEmpty checks the 0-byte edge: metadata-only archive.
func TestRoundTripEmpty(t *testing.T) {
	assertRoundTrip(t, t.TempDir(), "empty", []byte{})
}

// TestRoundTripSingleByte checks a 1-byte file.
func TestRoundTripSingleByte(t *testing.T) {
	assertRoundTrip(t, t.TempDir(), "one", []byte("x"))
}

// TestRoundTripSingleSymbol checks the lone-symbol edge (1000 copies of
// 'A') which uses the 1-bit code "0".
func TestRoundTripSingleSymbol(t *testing.T) {
	assertRoundTrip(t, t.TempDir(), "single", bytes.Repeat([]byte("A"), 1000))
}

// TestRoundTripAllBytes checks all 256 byte values (full alphabet).
func TestRoundTripAllBytes(t *testing.T) {
	data := make([]byte, 256)
	for i := range data {
		data[i] = byte(i)
	}
	assertRoundTrip(t, t.TempDir(), "allbytes", data)
}

// TestRoundTripSkewedBinary checks a binary payload with strong skew
// (exercises varied code lengths incl. padding).
func TestRoundTripSkewedBinary(t *testing.T) {
	dir := t.TempDir()
	var buf bytes.Buffer
	for i := 0; i < 5000; i++ {
		buf.WriteByte(byte(i % 7)) // heavy skew
		buf.WriteByte(byte((i * 31) % 256))
	}
	assertRoundTrip(t, dir, "skewed", buf.Bytes())
}

// TestSamePathRejected checks that identical input/output paths are
// rejected for both compress and decompress without touching the file.
func TestSamePathRejected(t *testing.T) {
	dir := t.TempDir()
	path := writeFixture(t, dir, "same.txt", []byte("hello huffman hello hello!!\n"))

	if err := CompressFile(path, path); err == nil {
		t.Error("CompressFile(same, same): expected error, got nil")
	}
	if err := DecompressFile(path, path); err == nil {
		t.Error("DecompressFile(same, same): expected error, got nil")
	}
	got, err := os.ReadFile(path)
	if err != nil || string(got) != "hello huffman hello hello!!\n" {
		t.Errorf("same-path file was modified (err=%v, content=%q)", err, got)
	}
}

// TestCompressMissingInput checks a clean error and no output file when the
// input does not exist.
func TestCompressMissingInput(t *testing.T) {
	dir := t.TempDir()
	out := filepath.Join(dir, "nope.huf")
	if err := CompressFile(filepath.Join(dir, "missing.bin"), out); err == nil {
		t.Error("CompressFile(missing): expected error, got nil")
	}
	if fileExists(out) {
		t.Error("partial output left behind after failed compress")
	}
}

// TestDecompressMissingInput checks a clean error for a missing archive.
func TestDecompressMissingInput(t *testing.T) {
	dir := t.TempDir()
	out := filepath.Join(dir, "out.bin")
	if err := DecompressFile(filepath.Join(dir, "missing.huf"), out); err == nil {
		t.Error("DecompressFile(missing): expected error, got nil")
	}
	if fileExists(out) {
		t.Error("output left behind after failed decompress")
	}
}

// TestCorruptArchiveRejected corrupts a mid-payload byte (never the tail,
// where flips can land in padding bits and "heal") and checks decompression
// fails and leaves no partial output.
func TestCorruptArchiveRejected(t *testing.T) {
	dir := t.TempDir()
	data := bytes.Repeat([]byte("Huffman coding assigns shorter bit codes to frequent symbols. "), 40)
	src := writeFixture(t, dir, "orig.txt", data)
	arc := filepath.Join(dir, "orig.huf")
	if err := CompressFile(src, arc); err != nil {
		t.Fatalf("CompressFile: %v", err)
	}

	raw, err := os.ReadFile(arc)
	if err != nil {
		t.Fatalf("read archive: %v", err)
	}
	corrupt := append([]byte(nil), raw...)
	mid := len(corrupt) / 2 // mid-payload: real code bits, not padding
	corrupt[mid] ^= 0xFF
	badArc := writeFixture(t, dir, "corrupt.huf", corrupt)

	badOut := filepath.Join(dir, "bad.out")
	if err := DecompressFile(badArc, badOut); err == nil {
		t.Fatal("DecompressFile(corrupt): expected error, got nil")
	}
	if fileExists(badOut) {
		t.Error("partial output left behind for corrupt archive")
	}
}

// TestCorruptHeaderRejected checks a header-corrupted archive (bad magic)
// is rejected with no output left behind.
func TestCorruptHeaderRejected(t *testing.T) {
	dir := t.TempDir()
	src := writeFixture(t, dir, "orig.txt", []byte("hello huffman\n"))
	arc := filepath.Join(dir, "orig.huf")
	if err := CompressFile(src, arc); err != nil {
		t.Fatalf("CompressFile: %v", err)
	}
	raw, err := os.ReadFile(arc)
	if err != nil {
		t.Fatalf("read archive: %v", err)
	}
	corrupt := append([]byte(nil), raw...)
	corrupt[0] = 'X' // break the magic
	badArc := writeFixture(t, dir, "badmagic.huf", corrupt)

	badOut := filepath.Join(dir, "bad.out")
	if err := DecompressFile(badArc, badOut); err == nil {
		t.Fatal("DecompressFile(bad magic): expected error, got nil")
	}
	if fileExists(badOut) {
		t.Error("output left behind for bad-magic archive")
	}
}

// TestTamperedFileVerifyFails appends tamper bytes to a restored file and
// checks verify rejects it (SHA-256 mismatch).
func TestTamperedFileVerifyFails(t *testing.T) {
	dir := t.TempDir()
	src := writeFixture(t, dir, "orig.txt", []byte("hello huffman hello hello!!\n"))
	arc := filepath.Join(dir, "orig.huf")
	out := filepath.Join(dir, "orig.out")
	if err := CompressFile(src, arc); err != nil {
		t.Fatalf("CompressFile: %v", err)
	}
	if err := DecompressFile(arc, out); err != nil {
		t.Fatalf("DecompressFile: %v", err)
	}
	f, err := os.OpenFile(out, os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		t.Fatalf("open restored: %v", err)
	}
	if _, err := f.WriteString("tampered\n"); err != nil {
		t.Fatalf("tamper: %v", err)
	}
	f.Close()

	if err := VerifyDecompressedFile(arc, out); err == nil {
		t.Error("VerifyDecompressedFile(tampered): expected error, got nil")
	}
}

// TestVerifyWrongPairingFails checks verify against the wrong archive.
func TestVerifyWrongPairingFails(t *testing.T) {
	dir := t.TempDir()
	a := writeFixture(t, dir, "a.txt", []byte("alpha alpha alpha\n"))
	b := writeFixture(t, dir, "b.txt", []byte("beta beta beta beta\n"))
	arcA := filepath.Join(dir, "a.huf")
	outB := filepath.Join(dir, "b.out")
	if err := CompressFile(a, arcA); err != nil {
		t.Fatalf("CompressFile(a): %v", err)
	}
	if err := CompressFile(b, filepath.Join(dir, "b.huf")); err != nil {
		t.Fatalf("CompressFile(b): %v", err)
	}
	if err := DecompressFile(filepath.Join(dir, "b.huf"), outB); err != nil {
		t.Fatalf("DecompressFile(b): %v", err)
	}
	if err := VerifyDecompressedFile(arcA, outB); err == nil {
		t.Error("VerifyDecompressedFile(wrong pairing): expected error, got nil")
	}
}

// TestDecompressNonArchiveRejected checks a plain text file fed to
// decompress errors cleanly (bad magic) with no output left.
func TestDecompressNonArchiveRejected(t *testing.T) {
	dir := t.TempDir()
	src := writeFixture(t, dir, "plain.txt", []byte("this is definitely not a huffman archive........"))
	out := filepath.Join(dir, "out.txt")
	err := DecompressFile(src, out)
	if err == nil {
		t.Fatal("DecompressFile(plain text): expected error, got nil")
	}
	if !errors.Is(err, header.ErrInvalidArchive) {
		t.Errorf("DecompressFile(plain text) err = %v, want ErrInvalidArchive wrap", err)
	}
	if fileExists(out) {
		t.Error("output left behind for non-archive input")
	}
}

// --- Engine / format-aware driver tests (C parity: engines v1/v2/v3) ---

// compressWithEngineBytes compresses data with the named engine and
// returns the archive bytes.
func compressWithEngineBytes(t *testing.T, dir, tag, engineName string, data []byte) []byte {
	t.Helper()
	eng := findEngineForTest(t, engineName)
	src := writeFixture(t, dir, tag+".bin", data)
	arc := filepath.Join(dir, tag+".huf")
	if err := CompressFileWithEngine(eng, src, arc); err != nil {
		t.Fatalf("%s: CompressFileWithEngine(%s): %v", tag, engineName, err)
	}
	raw, err := os.ReadFile(arc)
	if err != nil {
		t.Fatalf("read archive: %v", err)
	}
	return raw
}

// findEngineForTest returns a registered engine by name or fails the test.
func findEngineForTest(t *testing.T, name string) *engine.Engine {
	t.Helper()
	e := engine.FindEngine(name)
	if e == nil {
		t.Fatalf("engine %q not registered", name)
	}
	return e
}

// TestEngineByteIdentity checks v1 and v2 emit byte-identical HUF1
// archives, and v3 emits HUF2 (mirrors C shell test 7b).
func TestEngineByteIdentity(t *testing.T) {
	dir := t.TempDir()
	data := bytes.Repeat([]byte("Huffman coding assigns shorter bit codes. "), 200)

	v1 := compressWithEngineBytes(t, dir, "v1", "v1", data)
	v2 := compressWithEngineBytes(t, dir, "v2", "v2", data)
	if !bytes.Equal(v1, v2) {
		t.Error("v1 and v2 HUF1 archives differ, want byte-identical")
	}
	if len(v1) < 4 || string(v1[0:4]) != "HUF1" {
		t.Errorf("v1 magic = %q, want HUF1", v1[:4])
	}

	v3 := compressWithEngineBytes(t, dir, "v3", "v3", data)
	if len(v3) < 4 || string(v3[0:4]) != "HUF2" {
		t.Errorf("v3 magic = %q, want HUF2", v3[:4])
	}
	if v3[4] != 2 {
		t.Errorf("v3 version byte = %d, want 2", v3[4])
	}
}

// TestEngineCrossDecode checks each engine decodes the others' HUF1
// archives (strict matching-engine decode) and auto-decode of both
// formats, plus verify for both (mirrors C shell tests 7b/7c).
func TestEngineCrossDecode(t *testing.T) {
	dir := t.TempDir()
	data := bytes.Repeat([]byte("cross engine decode check 12345 "), 100)
	src := writeFixture(t, dir, "x.bin", data)

	for _, name := range []string{"v1", "v2", "v3"} {
		eng := findEngineForTest(t, name)
		arc := filepath.Join(dir, "x_"+name+".huf")
		if err := CompressFileWithEngine(eng, src, arc); err != nil {
			t.Fatalf("compress %s: %v", name, err)
		}
		// Auto-decode (no engine): must detect format and decode.
		out := filepath.Join(dir, "x_"+name+".auto")
		if err := DecompressFile(arc, out); err != nil {
			t.Fatalf("auto-decompress %s archive: %v", name, err)
		}
		got, err := os.ReadFile(out)
		if err != nil || !bytes.Equal(got, data) {
			t.Errorf("auto-decode %s archive mismatch (err=%v)", name, err)
		}
		// Explicit matching-engine decode.
		out2 := filepath.Join(dir, "x_"+name+".explicit")
		if err := DecompressFileWithEngine(eng, arc, out2); err != nil {
			t.Fatalf("explicit %s decompress: %v", name, err)
		}
		// Verify both formats.
		if err := VerifyDecompressedFile(arc, out); err != nil {
			t.Errorf("verify %s archive: %v", name, err)
		}
	}

	// Cross HUF1: v1 archive decoded by v2 (both HUF1) and vice versa.
	v1arc := filepath.Join(dir, "x_v1.huf")
	v2arc := filepath.Join(dir, "x_v2.huf")
	out := filepath.Join(dir, "x_cross.out")
	if err := DecompressFileWithEngine(findEngineForTest(t, "v2"), v1arc, out); err != nil {
		t.Fatalf("v2 decodes v1 archive: %v", err)
	}
	if got, _ := os.ReadFile(out); !bytes.Equal(got, data) {
		t.Error("v2-on-v1 decode mismatch")
	}
	if err := DecompressFileWithEngine(findEngineForTest(t, "v1"), v2arc, out); err != nil {
		t.Fatalf("v1 decodes v2 archive: %v", err)
	}
}

// TestEngineMismatchRejected checks an explicitly selected engine whose
// format mismatches the archive fails cleanly with no partial output.
func TestEngineMismatchRejected(t *testing.T) {
	dir := t.TempDir()
	data := []byte("mismatch check mismatch check\n")
	src := writeFixture(t, dir, "m.bin", data)

	// HUF2 archive, HUF1 engine.
	arc3 := filepath.Join(dir, "m_v3.huf")
	if err := CompressFileWithEngine(findEngineForTest(t, "v3"), src, arc3); err != nil {
		t.Fatalf("compress v3: %v", err)
	}
	out := filepath.Join(dir, "m_bad.out")
	if err := DecompressFileWithEngine(findEngineForTest(t, "v1"), arc3, out); err == nil {
		t.Fatal("v1 decompressing HUF2 archive: expected error, got nil")
	}
	if fileExists(out) {
		t.Error("partial output left behind after engine mismatch")
	}

	// HUF1 archive, HUF2 engine.
	arc1 := filepath.Join(dir, "m_v1.huf")
	if err := CompressFileWithEngine(findEngineForTest(t, "v1"), src, arc1); err != nil {
		t.Fatalf("compress v1: %v", err)
	}
	if err := DecompressFileWithEngine(findEngineForTest(t, "v3"), arc1, out); err == nil {
		t.Fatal("v3 decompressing HUF1 archive: expected error, got nil")
	}
	if fileExists(out) {
		t.Error("partial output left behind after engine mismatch (reverse)")
	}
}

// TestDefaultEngineIsV3 checks the default compress engine is v3 (HUF2)
// when enabled, matching C.
func TestDefaultEngineIsV3(t *testing.T) {
	dir := t.TempDir()
	data := bytes.Repeat([]byte("default engine check "), 50)
	src := writeFixture(t, dir, "d.bin", data)
	arc := filepath.Join(dir, "d.huf")
	if err := CompressFile(src, arc); err != nil {
		t.Fatalf("CompressFile(default): %v", err)
	}
	raw, err := os.ReadFile(arc)
	if err != nil {
		t.Fatalf("read archive: %v", err)
	}
	if len(raw) < 4 || string(raw[0:4]) != "HUF2" {
		t.Errorf("default archive magic = %q, want HUF2 (v3 default)", raw[:4])
	}
}

// TestEngineFixturesRoundTrip checks empty/single-symbol/all-bytes
// fixtures through every engine.
func TestEngineFixturesRoundTrip(t *testing.T) {
	fixtures := map[string][]byte{
		"empty":  {},
		"single": bytes.Repeat([]byte("A"), 1000),
		"one":    []byte("x"),
	}
	all := make([]byte, 256)
	for i := range all {
		all[i] = byte(i)
	}
	fixtures["allbytes"] = all

	for tag, data := range fixtures {
		for _, name := range []string{"v1", "v2", "v3"} {
			dir := t.TempDir()
			eng := findEngineForTest(t, name)
			src := writeFixture(t, dir, tag+".bin", data)
			arc := filepath.Join(dir, tag+".huf")
			out := filepath.Join(dir, tag+".out")
			if err := CompressFileWithEngine(eng, src, arc); err != nil {
				t.Fatalf("%s/%s compress: %v", tag, name, err)
			}
			if err := DecompressFile(arc, out); err != nil {
				t.Fatalf("%s/%s decompress: %v", tag, name, err)
			}
			got, err := os.ReadFile(out)
			if err != nil || !bytes.Equal(got, data) {
				t.Errorf("%s/%s round-trip mismatch (err=%v)", tag, name, err)
			}
		}
	}
}

// TestDeepCodeRoundTrip exercises >12-bit paths (and the >64-bit HUF1
// fallback) with Fibonacci frequencies forcing deep trees.
func TestDeepCodeRoundTrip(t *testing.T) {
	dir := t.TempDir()
	fib := []int{1, 1}
	for len(fib) < 40 {
		fib = append(fib, fib[len(fib)-1]+fib[len(fib)-2])
	}
	var data []byte
	for i, f := range fib {
		n := f / 1000
		if n < 1 {
			n = 1
		}
		data = append(data, bytes.Repeat([]byte{byte(65 + i)}, n)...)
	}
	src := writeFixture(t, dir, "deep.bin", data)

	// v1 == v2 byte-identical even on the deep tree (>64-bit fallback).
	v1 := compressWithEngineBytes(t, dir, "deepv1", "v1", data)
	v2 := compressWithEngineBytes(t, dir, "deepv2", "v2", data)
	if !bytes.Equal(v1, v2) {
		t.Error("deep-tree v1/v2 archives differ, want byte-identical")
	}
	for _, name := range []string{"v1", "v2", "v3"} {
		eng := findEngineForTest(t, name)
		arc := filepath.Join(dir, "deep_"+name+".huf")
		if err := CompressFileWithEngine(eng, src, arc); err != nil {
			t.Fatalf("deep compress %s: %v", name, err)
		}
		out := filepath.Join(dir, "deep_"+name+".out")
		if err := DecompressFile(arc, out); err != nil {
			t.Fatalf("deep decompress %s: %v", name, err)
		}
		if got, _ := os.ReadFile(out); !bytes.Equal(got, data) {
			t.Errorf("deep %s round-trip mismatch", name)
		}
	}
	// Explicit cross-decode on the deep tree.
	out := filepath.Join(dir, "deep_cross.out")
	if err := DecompressFileWithEngine(findEngineForTest(t, "v2"), filepath.Join(dir, "deep_v1.huf"), out); err != nil {
		t.Fatalf("deep cross v1->v2: %v", err)
	}
	if got, _ := os.ReadFile(out); !bytes.Equal(got, data) {
		t.Error("deep cross-decode mismatch")
	}
}

// TestHUF2SmallerHeader checks v3's fixed 304-byte header beats HUF1's
// 48+9*256=2352 bytes on a full-alphabet input.
func TestHUF2SmallerHeader(t *testing.T) {
	dir := t.TempDir()
	data := make([]byte, 256*16)
	for i := range data {
		data[i] = byte(i % 256)
	}
	v1 := compressWithEngineBytes(t, dir, "fullv1", "v1", data)
	v3 := compressWithEngineBytes(t, dir, "fullv3", "v3", data)
	// HUF1 header alone is 48+9*256 = 2352 bytes.
	if len(v1) <= 2352 {
		t.Fatalf("v1 archive = %d bytes, want > 2352 (full HUF1 header + payload)", len(v1))
	}
	if len(v3) > len(v1) {
		t.Errorf("v3 archive (%d) not smaller than v1 (%d) on full alphabet", len(v3), len(v1))
	}
}
