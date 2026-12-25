package bitstream

import (
	"bytes"
	"errors"
	"io"
	"testing"
)

// writeBits writes a "0"/"1" string through a Writer into a buffer and
// returns the produced bytes and the flush padding.
func writeBits(t *testing.T, bits string) []byte {
	t.Helper()
	var buf bytes.Buffer
	w := NewWriter(&buf)
	for i := 0; i < len(bits); i++ {
		if err := w.WriteBit(bits[i] - '0'); err != nil {
			t.Fatalf("WriteBit: %v", err)
		}
	}
	pad, err := w.Flush()
	if err != nil {
		t.Fatalf("Flush: %v", err)
	}
	_ = pad
	return buf.Bytes()
}

// TestWriterEmptyFlush checks that flushing with no bits produces no bytes
// and pad 0.
func TestWriterEmptyFlush(t *testing.T) {
	var buf bytes.Buffer
	w := NewWriter(&buf)
	pad, err := w.Flush()
	if err != nil {
		t.Fatalf("Flush: %v", err)
	}
	if pad != 0 {
		t.Errorf("pad = %d, want 0", pad)
	}
	if buf.Len() != 0 {
		t.Errorf("bytes = %d, want 0", buf.Len())
	}
}

// TestWriterEightBits checks MSB-first assembly: "10110010" -> 0xB2, pad 0.
func TestWriterEightBits(t *testing.T) {
	var buf bytes.Buffer
	w := NewWriter(&buf)
	for _, b := range []byte{1, 0, 1, 1, 0, 0, 1, 0} {
		if err := w.WriteBit(b); err != nil {
			t.Fatalf("WriteBit: %v", err)
		}
	}
	pad, err := w.Flush()
	if err != nil {
		t.Fatalf("Flush: %v", err)
	}
	if pad != 0 {
		t.Errorf("pad = %d, want 0", pad)
	}
	got := buf.Bytes()
	if len(got) != 1 || got[0] != 0xB2 {
		t.Errorf("bytes = % x, want [b2]", got)
	}
}

// TestWriterPartialBytePadding checks zero right-padding: "101" -> 0xA0
// with pad 5.
func TestWriterPartialBytePadding(t *testing.T) {
	var buf bytes.Buffer
	w := NewWriter(&buf)
	for _, b := range []byte{1, 0, 1} {
		if err := w.WriteBit(b); err != nil {
			t.Fatalf("WriteBit: %v", err)
		}
	}
	pad, err := w.Flush()
	if err != nil {
		t.Fatalf("Flush: %v", err)
	}
	if pad != 5 {
		t.Errorf("pad = %d, want 5", pad)
	}
	got := buf.Bytes()
	if len(got) != 1 || got[0] != 0xA0 {
		t.Errorf("bytes = % x, want [a0]", got)
	}
}

// TestWriterCodeChecks the convenience WriteCode path: bits {1,0,1} produce
// the same byte as three WriteBit calls.
func TestWriterCode(t *testing.T) {
	var buf bytes.Buffer
	w := NewWriter(&buf)
	if err := w.WriteCode([]byte{1, 0, 1}); err != nil {
		t.Fatalf("WriteCode: %v", err)
	}
	pad, err := w.Flush()
	if err != nil {
		t.Fatalf("Flush: %v", err)
	}
	if pad != 5 || buf.Len() != 1 || buf.Bytes()[0] != 0xA0 {
		t.Errorf("got pad=%d bytes=% x, want pad=5 [a0]", pad, buf.Bytes())
	}
}

// TestReaderRoundTripAndCleanEOF checks the 9-bit stream "101100101"
// round-trips MSB-first and audits clean with pad 7.
func TestReaderRoundTripAndCleanEOF(t *testing.T) {
	data := writeBits(t, "101100101")
	if len(data) != 2 {
		t.Fatalf("wrote %d bytes, want 2", len(data))
	}
	r := NewReader(bytes.NewReader(data))
	const bits = "101100101"
	for i := 0; i < len(bits); i++ {
		bit, err := r.ReadBit()
		if err != nil {
			t.Fatalf("ReadBit %d: %v", i, err)
		}
		if bit != bits[i]-'0' {
			t.Errorf("bit %d = %d, want %d", i, bit, bits[i]-'0')
		}
	}
	if err := r.VerifyCleanEOF(7); err != nil {
		t.Errorf("VerifyCleanEOF(7) = %v, want nil", err)
	}
}

// TestReaderWrongPaddingRejected checks that a mismatched expected padding
// is rejected.
func TestReaderWrongPaddingRejected(t *testing.T) {
	data := writeBits(t, "101100101")
	r := NewReader(bytes.NewReader(data))
	for i := 0; i < 9; i++ {
		if _, err := r.ReadBit(); err != nil {
			t.Fatalf("ReadBit %d: %v", i, err)
		}
	}
	if err := r.VerifyCleanEOF(3); err == nil {
		t.Error("VerifyCleanEOF(3) accepted wrong padding, want error")
	}
}

// TestReaderNonZeroPaddingRejected checks that a set padding bit is
// rejected (0x80 -> 0x81 flips the last pad bit).
func TestReaderNonZeroPaddingRejected(t *testing.T) {
	r := NewReader(bytes.NewReader([]byte{0xB2, 0x81}))
	for i := 0; i < 9; i++ {
		if _, err := r.ReadBit(); err != nil {
			t.Fatalf("ReadBit %d: %v", i, err)
		}
	}
	if err := r.VerifyCleanEOF(7); err == nil {
		t.Error("VerifyCleanEOF accepted non-zero padding bits, want error")
	}
}

// TestReaderTrailingByteRejected checks that an extra byte past the payload
// is rejected.
func TestReaderTrailingByteRejected(t *testing.T) {
	r := NewReader(bytes.NewReader([]byte{0xB2, 0x80, 0x00}))
	for i := 0; i < 9; i++ {
		if _, err := r.ReadBit(); err != nil {
			t.Fatalf("ReadBit %d: %v", i, err)
		}
	}
	if err := r.VerifyCleanEOF(7); err == nil {
		t.Error("VerifyCleanEOF accepted trailing byte, want error")
	}
}

// TestReaderPastEOF checks that reading past the end returns io.EOF
// (clean), distinguishable from an I/O failure via ErrIO.
func TestReaderPastEOF(t *testing.T) {
	r := NewReader(bytes.NewReader([]byte{0xFF}))
	for i := 0; i < 8; i++ {
		bit, err := r.ReadBit()
		if err != nil || bit != 1 {
			t.Fatalf("bit %d = %d, err=%v, want 1/nil", i, bit, err)
		}
	}
	_, err := r.ReadBit()
	if !errors.Is(err, io.EOF) {
		t.Errorf("ReadBit past EOF err = %v, want io.EOF", err)
	}
	if errors.Is(err, ErrIO) {
		t.Errorf("clean EOF must not wrap ErrIO, got %v", err)
	}
}

// errReader fails every read with a non-EOF error to exercise the I/O
// failure path.
type errReader struct{ err error }

// Read always returns the configured non-EOF error.
func (r errReader) Read([]byte) (int, error) { return 0, r.err }

// TestReaderIOError checks that a non-EOF read failure wraps ErrIO.
func TestReaderIOError(t *testing.T) {
	r := NewReader(errReader{err: errors.New("disk on fire")})
	_, err := r.ReadBit()
	if !errors.Is(err, ErrIO) {
		t.Errorf("ReadBit err = %v, want wrap of ErrIO", err)
	}
	if errors.Is(err, io.EOF) {
		t.Errorf("I/O failure must not look like clean EOF: %v", err)
	}
}

// errWriter fails every write to exercise the writer error path.
type errWriter struct{ err error }

// Write always returns the configured error.
func (w errWriter) Write([]byte) (int, error) { return 0, w.err }

// TestWriterWriteError checks that a failing underlying writer surfaces its
// error from Flush (and sticks for later calls).
func TestWriterWriteError(t *testing.T) {
	w := NewWriter(errWriter{err: errors.New("no space")})
	for i := 0; i < 8; i++ {
		_ = w.WriteBit(1)
	}
	if _, err := w.Flush(); err == nil {
		t.Error("Flush after failed write: expected error, got nil")
	}
	if err := w.WriteBit(0); err == nil {
		t.Error("WriteBit after sticky error: expected error, got nil")
	}
}
