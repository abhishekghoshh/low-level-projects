// 64-bit accumulator bitstream I/O for the fast engines (v2/v3).
//
// These types are the Go port of BitWriter64/BitReader64 in C's engine_v2.c
// (compiled there when ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3). The payload
// bit order is identical to the per-bit Writer/Reader (MSB-first within
// each byte); the 64-bit accumulator simply moves whole codes per call
// instead of one bit at a time, so archives stay byte-identical to v1.
//
// Zero-UB discipline from C translates to explicit shift guards in Go:
// every shift amount is kept in 0..63 by construction (see WriteBits and
// Refill).
package bitstream

import (
	"errors"
	"fmt"
	"io"

	"huffzip/internal/util"
)

// Writer64 pushes 1..64 LSB-aligned bits into an MSB-aligned accumulator
// and flushes whole big-endian words to the underlying writer. It mirrors
// the C BitWriter64 struct (with Go's bufio-free manual 64 KiB buffer).
type Writer64 struct {
	w        io.Writer
	buf      [ioBufferSize]byte
	bufPos   int
	accum    uint64 // Valid bits packed at MSB [63 .. 64-bitCount].
	bitCount uint32 // Valid bits currently in accum (0..64).
	err      error  // Sticky first write error, if any.
}

// NewWriter64 creates a Writer64 streaming to w.
func NewWriter64(w io.Writer) *Writer64 {
	return &Writer64{w: w}
}

// WriteBits pushes len (1..64) LSB-aligned bits into the MSB-aligned
// accumulator, flushing whole 64-bit words (big-endian) when full. Only
// the low len bits of bits are used. Every shift stays in 0..63, exactly
// as in C's bitwriter64_write_bits.
func (w *Writer64) WriteBits(bits uint64, length uint32) error {
	if length == 0 || length > 64 {
		return fmt.Errorf("invalid bit length %d (want 1..64)", length)
	}
	if w.err != nil {
		return w.err
	}
	if w.bitCount == 64 {
		if err := w.flushWord(); err != nil {
			w.err = err
			return err
		}
	}

	room := 64 - w.bitCount // Strictly 1..64.
	if length <= room {
		w.accum |= bits << (room - length) // Shift strictly 0..63.
		w.bitCount += length
	} else {
		rem := length - room   // Strictly 1..63.
		w.accum |= bits >> rem // Shift strictly 1..63.
		if err := w.flushWord(); err != nil {
			w.err = err
			return err
		}
		w.accum = bits << (64 - rem) // Shift strictly 1..63.
		w.bitCount = rem
	}
	return nil
}

// flushWord writes the full 64-bit accumulator as one big-endian word,
// resetting the accumulator afterwards.
func (w *Writer64) flushWord() error {
	if w.bufPos+8 > ioBufferSize {
		if _, err := w.w.Write(w.buf[:w.bufPos]); err != nil {
			return err
		}
		w.bufPos = 0
	}
	util.PutUint64BE(w.buf[w.bufPos:w.bufPos+8], w.accum)
	w.bufPos += 8
	w.accum = 0
	w.bitCount = 0
	return nil
}

// Flush writes any remaining whole bytes plus one zero-padded final byte,
// and reports how many padding bits were added (0..7). It mirrors C's
// bitwriter64_flush.
func (w *Writer64) Flush() (paddingBits uint8, err error) {
	if w.err != nil {
		return 0, w.err
	}
	var pad uint8
	for w.bitCount >= 8 {
		if w.bufPos == ioBufferSize {
			if _, err := w.w.Write(w.buf[:w.bufPos]); err != nil {
				w.err = err
				return 0, err
			}
			w.bufPos = 0
		}
		w.buf[w.bufPos] = byte(w.accum >> 56)
		w.bufPos++
		w.accum <<= 8
		w.bitCount -= 8
	}
	if w.bitCount > 0 {
		if w.bufPos == ioBufferSize {
			if _, err := w.w.Write(w.buf[:w.bufPos]); err != nil {
				w.err = err
				return 0, err
			}
			w.bufPos = 0
		}
		pad = uint8(8 - w.bitCount)
		w.buf[w.bufPos] = byte(w.accum >> 56)
		w.bufPos++
		w.accum = 0
		w.bitCount = 0
	}
	if w.bufPos > 0 {
		if _, err := w.w.Write(w.buf[:w.bufPos]); err != nil {
			w.err = err
			return 0, err
		}
		w.bufPos = 0
	}
	return pad, nil
}

// Reader64 reads MSB-first bits through a 64-bit accumulator. Unread bits
// live at the MSB of accum; the top bits are the next bits to consume. It
// mirrors the C BitReader64 struct.
type Reader64 struct {
	r         io.Reader
	buf       [ioBufferSize]byte
	bufLen    int
	bufPos    int
	accum     uint64 // Unread bits at MSB [63 .. 64-bitsAvail].
	bitsAvail uint32 // Unread bits currently in accum (0..64).
	eof       bool
	ioError   bool
}

// NewReader64 creates a Reader64 streaming from r.
func NewReader64(r io.Reader) *Reader64 {
	return &Reader64{r: r}
}

// Refill tops the accumulator toward 64 bits, mirroring C's
// bitreader64_refill: a bulk 8-byte fast path when at least 8 bytes remain
// in the buffer, otherwise a byte-at-a-time tail path. Every consumed byte
// stays accounted in bufPos and true EOF records exactly the final-byte
// remainder (bitsAvail never fabricates bits). Shifts stay in 0..63.
func (r *Reader64) Refill() {
	if r.eof || r.bitsAvail > 56 {
		return
	}

	// Fast path: bulk 64-bit load when >= 8 bytes remain in buffer.
	if r.bufPos+8 <= r.bufLen {
		next := util.GetUint64BE(r.buf[r.bufPos : r.bufPos+8])
		consumed := (64 - r.bitsAvail) >> 3      // 1..8
		newBits := r.bitsAvail + (consumed << 3) // 57..64
		unusedLow := uint64(64 - newBits)        // 0..7
		var mask uint64
		if unusedLow < 64 {
			mask = ^uint64(0) << unusedLow
		}
		r.accum |= (next >> r.bitsAvail) & mask
		r.bufPos += int(consumed)
		r.bitsAvail = newBits
		return
	}

	// Tail / refill path across buffer boundaries.
	for r.bitsAvail <= 56 {
		if r.bufPos == r.bufLen {
			n, err := r.r.Read(r.buf[:])
			r.bufLen = n
			r.bufPos = 0
			if n == 0 {
				if err != nil && !errors.Is(err, io.EOF) {
					r.ioError = true
				}
				r.eof = true
				break
			}
		}
		b := r.buf[r.bufPos]
		r.bufPos++
		r.accum |= uint64(b) << (56 - r.bitsAvail) // Shift strictly 0..56.
		r.bitsAvail += 8
		if r.bufPos == r.bufLen && r.bitsAvail <= 56 {
			// Loop back to refill the (now empty) buffer; the guard at
			// the top of the loop re-checks capacity and EOF.
			continue
		}
	}
}

// Peek returns the current accumulator value (the top bits are the next
// unread bits), mirroring C's bitreader64_peek.
func (r *Reader64) Peek() uint64 { return r.accum }

// BitsAvail returns the number of unread bits in the accumulator.
func (r *Reader64) BitsAvail() uint32 { return r.bitsAvail }

// Consume drops the top len bits from the accumulator (len 0..64,
// pre-checked by the caller), mirroring C's bitreader64_consume.
func (r *Reader64) Consume(length uint32) {
	if length >= 64 {
		r.accum = 0
	} else {
		r.accum <<= length
	}
	r.bitsAvail -= length
}

// IsEOF reports whether the underlying stream has ended.
func (r *Reader64) IsEOF() bool { return r.eof }

// HasIOError reports whether a refill hit a non-EOF read failure.
func (r *Reader64) HasIOError() bool { return r.ioError }

// VerifyCleanEOF64 verifies strict stream-end alignment for the 64-bit
// reader: exactly expectedPadding zero bits remain and no trailing data
// follows. It mirrors C's bitreader64_verify_clean_eof.
func (r *Reader64) VerifyCleanEOF64(expectedPadding uint8) error {
	if r.ioError {
		return fmt.Errorf("read error while decompressing archive")
	}
	if r.bitsAvail != uint32(expectedPadding) {
		return fmt.Errorf("corrupted bitstream (expected %d padding bits, found %d)", expectedPadding, r.bitsAvail)
	}
	if expectedPadding > 0 {
		if (r.accum >> (64 - uint32(expectedPadding))) != 0 {
			return fmt.Errorf("corrupted bitstream (non-zero padding bits)")
		}
	}
	if r.bufPos < r.bufLen {
		return fmt.Errorf("corrupted archive (unexpected trailing data)")
	}
	var extra [1]byte
	n, err := r.r.Read(extra[:])
	if n > 0 {
		return fmt.Errorf("corrupted archive (extra bytes past end of payload)")
	}
	if err != nil && !errors.Is(err, io.EOF) {
		return fmt.Errorf("i/o read error while checking end of archive: %w", err)
	}
	return nil
}
