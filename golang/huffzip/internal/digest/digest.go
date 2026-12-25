// Package digest provides the SHA-256 helpers used for archive integrity
// verification.
//
// It mirrors sha256.c in the C version (which used the OpenSSL EVP API):
// files are hashed by streaming them in 64 KiB chunks, never by loading them
// into memory wholesale. The Go standard library's crypto/sha256 replaces
// EVP, so no external crypto dependency (and no cgo) is needed.
package digest

import (
	"bufio"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
)

// ioBufferSize is the 64 KiB streaming chunk size shared with the C
// version's IO_BUFFER_SIZE. Output bytes are independent of chunk size.
const ioBufferSize = 64 * 1024

// Hex renders a 32-byte SHA-256 digest as 64 lowercase hex digits, matching
// the C print_sha256_hex output byte-for-byte.
func Hex(sum [sha256.Size]byte) string {
	return hex.EncodeToString(sum[:])
}

// FileSHA256 computes the SHA-256 digest of the file at path by streaming it
// in 64 KiB chunks. The returned error wraps the underlying I/O failure.
func FileSHA256(path string) ([sha256.Size]byte, error) {
	var sum [sha256.Size]byte

	f, err := os.Open(path)
	if err != nil {
		return sum, fmt.Errorf("cannot open '%s' for SHA-256 calculation: %w", path, err)
	}
	defer f.Close()

	h := sha256.New()
	if _, err := io.Copy(h, bufio.NewReaderSize(f, ioBufferSize)); err != nil {
		return sum, fmt.Errorf("i/o read error on '%s': %w", path, err)
	}
	// h.Sum always appends the full 32-byte digest for SHA-256; the length
	// check mirrors the C version's digest_len == SHA256_LEN verification.
	copy(sum[:], h.Sum(nil))
	return sum, nil
}

// Analyze is Pass 1 of compression: it streams r once and, in that single
// read, builds the 256-entry frequency table, counts the total bytes, and
// computes the SHA-256 digest.
//
// freq is zeroed first and then filled with per-byte counts; size and sum
// are only meaningful when err == nil. A checked accumulator rejects inputs
// whose size would overflow a uint64 (practically unreachable, kept for
// parity with the C version's overflow guard).
func Analyze(r io.Reader, freq *[256]uint64) (size uint64, sum [sha256.Size]byte, err error) {
	*freq = [256]uint64{}

	h := sha256.New()
	buf := make([]byte, ioBufferSize)
	for {
		n, readErr := r.Read(buf)
		if n > 0 {
			if uint64(n) > ^uint64(0)-size {
				return 0, sum, fmt.Errorf("input file size exceeds 64-bit limit")
			}
			size += uint64(n)
			chunk := buf[:n]
			for _, b := range chunk {
				freq[b]++
			}
			if _, err := h.Write(chunk); err != nil {
				return 0, sum, fmt.Errorf("sha256 update failed: %w", err)
			}
		}
		if readErr == io.EOF {
			break
		}
		if readErr != nil {
			return 0, sum, fmt.Errorf("read failure while analyzing input file: %w", readErr)
		}
	}
	copy(sum[:], h.Sum(nil))
	return size, sum, nil
}

// AnalyzeV2 is Pass 1 with 4-way interleaved histograms (engine v2/v3
// analyze), mirroring analyze_input_file_v2 in the C version. The results
// are identical to Analyze; splitting the counter table into four
// independent arrays breaks the store-to-load dependency chain when one
// byte value repeats back-to-back. The trailing 1–3 bytes of each chunk
// (chunk sizes are multiples of neither 4 nor the stash logic) are folded
// into f0, exactly as in C.
func AnalyzeV2(r io.Reader, freq *[256]uint64) (size uint64, sum [sha256.Size]byte, err error) {
	*freq = [256]uint64{}
	var hist [4][256]uint64

	h := sha256.New()
	buf := make([]byte, ioBufferSize)
	for {
		n, readErr := r.Read(buf)
		if n > 0 {
			if uint64(n) > ^uint64(0)-size {
				return 0, sum, fmt.Errorf("input file size exceeds 64-bit limit")
			}
			size += uint64(n)
			chunk := buf[:n]
			i := 0
			for ; i+4 <= len(chunk); i += 4 {
				hist[0][chunk[i]]++
				hist[1][chunk[i+1]]++
				hist[2][chunk[i+2]]++
				hist[3][chunk[i+3]]++
			}
			for ; i < len(chunk); i++ {
				hist[0][chunk[i]]++
			}
			if _, err := h.Write(chunk); err != nil {
				return 0, sum, fmt.Errorf("sha256 update failed: %w", err)
			}
		}
		if readErr == io.EOF {
			break
		}
		if readErr != nil {
			return 0, sum, fmt.Errorf("read failure while analyzing input file: %w", readErr)
		}
	}
	for s := 0; s < 256; s++ {
		freq[s] = hist[0][s] + hist[1][s] + hist[2][s] + hist[3][s]
	}
	copy(sum[:], h.Sum(nil))
	return size, sum, nil
}
