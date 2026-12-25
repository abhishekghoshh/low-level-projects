// Package bitstream provides buffered MSB-first bit I/O.
//
// Bits are packed most-significant-first within each byte: the first bit
// written becomes bit 7 of the first payload byte, and the final partial
// byte is zero-padded on the right. This mirrors bitstream.c in the C
// version exactly, including the strict clean-EOF audit used by the
// decoder. Both directions stream through a bufio buffer in 64 KiB chunks,
// so arbitrarily large files never need to be held in memory.
package bitstream

import (
	"bufio"
	"errors"
	"fmt"
	"io"
)

// ioBufferSize is the 64 KiB streaming chunk size, matching the C version's
// IO_BUFFER_SIZE. Output bytes are independent of chunk size.
const ioBufferSize = 64 * 1024

// ErrIO is returned (wrapped) by ReadBit when the underlying stream fails
// with an I/O error rather than ending cleanly at EOF, so callers can tell
// corruption apart from a read failure the way C's io_error flag did.
var ErrIO = errors.New("i/o read error")

// Writer packs bits MSB-first into bytes and streams them to an underlying
// writer. It mirrors the C BitWriter: a 64 KiB byte buffer plus one partial
// byte accumulates bits until 8 are collected.
type Writer struct {
	bw       *bufio.Writer
	curByte  byte
	bitCount uint8 // Bits currently packed into curByte (0..7).
	err      error // Sticky first write error, if any.
}

// NewWriter creates a Writer streaming to w through a 64 KiB buffer.
func NewWriter(w io.Writer) *Writer {
	return &Writer{bw: bufio.NewWriterSize(w, ioBufferSize)}
}

// WriteBit appends one bit (only the low bit is used) MSB-first to the
// output stream. It returns the first write error encountered, if any.
func (w *Writer) WriteBit(bit byte) error {
	if w.err != nil {
		return w.err
	}
	w.curByte = (w.curByte << 1) | (bit & 1)
	w.bitCount++
	if w.bitCount == 8 {
		if err := w.bw.WriteByte(w.curByte); err != nil {
			w.err = err
			return err
		}
		w.curByte = 0
		w.bitCount = 0
	}
	return nil
}

// WriteCode appends a whole Huffman code (a bit slice) to the stream. It is
// the encoder's inner loop: one call per input byte.
func (w *Writer) WriteCode(bits []byte) error {
	for _, b := range bits {
		if err := w.WriteBit(b); err != nil {
			return err
		}
	}
	return nil
}

// Flush pads any partial byte with zeros on the right, flushes the buffered
// bytes to the underlying writer, and reports how many padding bits were
// added to the final byte (0 when already byte-aligned, mirroring the C
// bitwriter_flush out-parameter). The padding count lets the caller
// cross-check the header's pre-computed padding_bits.
func (w *Writer) Flush() (paddingBits uint8, err error) {
	if w.err != nil {
		return 0, w.err
	}
	var pad uint8
	if w.bitCount > 0 {
		pad = 8 - w.bitCount
		w.curByte <<= pad // Zero-pad on the right.
		if err := w.bw.WriteByte(w.curByte); err != nil {
			w.err = err
			return 0, err
		}
		w.curByte = 0
		w.bitCount = 0
	}
	if err := w.bw.Flush(); err != nil {
		w.err = err
		return 0, err
	}
	return pad, nil
}

// Reader unpacks bits MSB-first from an underlying reader. It mirrors the C
// BitReader: a buffered byte source plus one current byte whose unread bits
// are tracked.
type Reader struct {
	br            *bufio.Reader
	curByte       byte
	bitsRemaining uint8 // Unread bits remaining in curByte (0..8).
	eof           bool  // Clean EOF reached on the underlying stream.
	ioErr         error // Non-EOF read failure, if any.
}

// NewReader creates a Reader streaming from r through a 64 KiB buffer.
func NewReader(r io.Reader) *Reader {
	return &Reader{br: bufio.NewReaderSize(r, ioBufferSize)}
}

// ReadBit reads the next bit (MSB-first) from the stream. It returns
// io.EOF at a clean end of stream and an error wrapping ErrIO on an I/O
// failure, mirroring the C distinction between clean EOF and io_error.
func (r *Reader) ReadBit() (byte, error) {
	if r.bitsRemaining == 0 {
		if r.eof {
			return 0, io.EOF
		}
		if r.ioErr != nil {
			return 0, r.ioErr
		}
		b, err := r.br.ReadByte()
		if err != nil {
			if errors.Is(err, io.EOF) {
				r.eof = true
				return 0, io.EOF
			}
			r.ioErr = fmt.Errorf("%w: %w", ErrIO, err)
			return 0, r.ioErr
		}
		r.curByte = b
		r.bitsRemaining = 8
	}
	bit := (r.curByte >> (r.bitsRemaining - 1)) & 1
	r.bitsRemaining--
	return bit, nil
}

// VerifyCleanEOF performs the strict stream-end audit after decoding:
// exactly expectedPadding zero bits must remain in the final byte, every
// padding bit must be 0, and no trailing unread byte may follow in the
// archive. Any violation is reported as a corruption error. This mirrors
// bitreader_verify_clean_eof in C, where bufio's lookahead replaces the
// manual buffer-position checks.
func (r *Reader) VerifyCleanEOF(expectedPadding uint8) error {
	if r.bitsRemaining != expectedPadding {
		return fmt.Errorf("corrupted bitstream (expected %d padding bits, found %d)", expectedPadding, r.bitsRemaining)
	}
	if expectedPadding > 0 {
		mask := byte((1 << expectedPadding) - 1)
		if r.curByte&mask != 0 {
			return fmt.Errorf("corrupted bitstream (non-zero padding bits)")
		}
	}
	if _, err := r.br.Peek(1); err == nil {
		return fmt.Errorf("corrupted archive (unexpected trailing data)")
	} else if !errors.Is(err, io.EOF) {
		return fmt.Errorf("i/o read error while checking end of archive: %w", err)
	}
	return nil
}
