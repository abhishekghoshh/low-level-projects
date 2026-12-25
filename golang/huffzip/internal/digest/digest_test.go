package digest

import (
	"crypto/sha256"
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// Known-answer SHA-256 vectors (machine-verified, never hand-copied):
//
//	empty: printf '' | shasum -a 256
//	"abc": printf 'abc' | shasum -a 256
const (
	emptySHA256 = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
	abcSHA256   = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
)

// TestHexRendersLowercase checks the 64-digit lowercase hex rendering.
func TestHexRendersLowercase(t *testing.T) {
	sum := sha256.Sum256([]byte("abc"))
	if got := Hex(sum); got != abcSHA256 {
		t.Errorf("Hex(sha256(\"abc\")) = %s, want %s", got, abcSHA256)
	}
	if len(Hex(sum)) != 64 {
		t.Errorf("Hex length = %d, want 64", len(Hex(sum)))
	}
}

// TestFileSHA256KnownVectors checks FileSHA256 against the empty and "abc"
// known-answer digests.
func TestFileSHA256KnownVectors(t *testing.T) {
	dir := t.TempDir()
	for name, content := range map[string]string{"empty": "", "abc": "abc"} {
		path := filepath.Join(dir, name+".bin")
		if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
			t.Fatalf("write fixture: %v", err)
		}
		sum, err := FileSHA256(path)
		if err != nil {
			t.Fatalf("FileSHA256(%q): %v", name, err)
		}
		want := emptySHA256
		if name == "abc" {
			want = abcSHA256
		}
		if got := hex.EncodeToString(sum[:]); got != want {
			t.Errorf("FileSHA256(%q) = %s, want %s", name, got, want)
		}
	}
}

// TestFileSHA256MissingFile ensures a clean error (no panic) on a bad path.
func TestFileSHA256MissingFile(t *testing.T) {
	if _, err := FileSHA256(filepath.Join(t.TempDir(), "does-not-exist")); err == nil {
		t.Error("FileSHA256 on missing file: expected error, got nil")
	}
}

// TestAnalyzeEmpty checks Pass 1 on empty input: zero size, zeroed table,
// and the SHA-256 of empty input.
func TestAnalyzeEmpty(t *testing.T) {
	var freq [256]uint64
	for i := range freq {
		freq[i] = 99 // must be zeroed by Analyze
	}
	size, sum, err := Analyze(strings.NewReader(""), &freq)
	if err != nil {
		t.Fatalf("Analyze(empty): %v", err)
	}
	if size != 0 {
		t.Errorf("Analyze(empty) size = %d, want 0", size)
	}
	if got := hex.EncodeToString(sum[:]); got != emptySHA256 {
		t.Errorf("Analyze(empty) digest = %s, want %s", got, emptySHA256)
	}
	for s, f := range freq {
		if f != 0 {
			t.Errorf("Analyze(empty) freq[%d] = %d, want 0", s, f)
		}
	}
}

// TestAnalyzeCountsFreqSizeDigest checks that one streaming pass produces
// the correct frequency table, total size, and digest for a known input.
func TestAnalyzeCountsFreqSizeDigest(t *testing.T) {
	input := "aabbc" // a=2, b=2, c=1
	var freq [256]uint64
	size, sum, err := Analyze(strings.NewReader(input), &freq)
	if err != nil {
		t.Fatalf("Analyze(%q): %v", input, err)
	}
	if size != uint64(len(input)) {
		t.Errorf("size = %d, want %d", size, len(input))
	}
	if freq['a'] != 2 || freq['b'] != 2 || freq['c'] != 1 {
		t.Errorf("freq a=%d b=%d c=%d, want 2/2/1", freq['a'], freq['b'], freq['c'])
	}
	want := sha256.Sum256([]byte(input))
	if sum != want {
		t.Errorf("digest = %x, want %x", sum, want)
	}
}
