// Shared v2/v3 fast-path helpers (the Go port of the fast_internal.h
// helpers defined in C's engine_v2.c, compiled there when
// ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3 — see registry.go for the Go
// equivalent): the single-symbol bulk codec and the register-local
// 64-bit accumulator encoder. Output bytes are identical to v1's.
package engine

import (
	"bufio"
	"errors"
	"fmt"
	"io"

	"huffzip/internal/bitstream"
	"huffzip/internal/header"
)

// ioBufferSize is the 64 KiB streaming chunk size, matching C's
// IO_BUFFER_SIZE.
const ioBufferSize = 64 * 1024

// encodeSingleSymbolFast encodes a single-symbol stream as bulk zero
// bits: the input must contain only the sole symbol, so the payload is
// exactly original_size zero bits. It mirrors C's
// encode_single_symbol_fast.
func encodeSingleSymbolFast(in io.Reader, out *bufio.Writer, hdr *header.Header, inPath, outPath string) error {
	inBuf := make([]byte, ioBufferSize)
	var encoded uint64
	for {
		n, readErr := in.Read(inBuf)
		encoded += uint64(n)
		if errors.Is(readErr, io.EOF) {
			break
		}
		if readErr != nil {
			return fmt.Errorf("read error during pass 2 on '%s': %w", inPath, readErr)
		}
	}
	if encoded != hdr.OriginalSize {
		return fmt.Errorf("input file size changed during compression")
	}

	totalOutBytes := hdr.OriginalSize/8 + boolToUint64(hdr.OriginalSize%8 > 0)
	zeroBuf := make([]byte, ioBufferSize)
	for totalOutBytes > 0 {
		chunk := totalOutBytes
		if chunk > ioBufferSize {
			chunk = ioBufferSize
		}
		if _, err := out.Write(zeroBuf[:chunk]); err != nil {
			return fmt.Errorf("write failure while encoding '%s': %w", outPath, err)
		}
		totalOutBytes -= chunk
	}
	return nil
}

// boolToUint64 returns 1 when b is true, else 0 (kept tiny and explicit
// instead of a helper import for a one-off conversion).
func boolToUint64(b bool) uint64 {
	if b {
		return 1
	}
	return 0
}

// encodeWithFastCodes is the register-local 64-bit accumulator encode
// (all codes ≤64 bits), mirroring C's encode_with_fast_codes. The
// accumulator locals stay in registers across the inner loop; whole
// 64-bit words are emitted big-endian. The flushed padding is verified
// against the header's pre-computed padding_bits.
func encodeWithFastCodes(in io.Reader, out *bufio.Writer, fastCodes *[256]FastCode, hdr *header.Header, inPath, outPath string) error {
	var accum uint64
	var bitCount uint32
	inBuf := make([]byte, ioBufferSize)
	var encoded uint64

	writeWord := func() error {
		_, err := writeU64BE(out, accum)
		return err
	}

	for {
		n, readErr := in.Read(inBuf)
		for i := 0; i < n; i++ {
			fc := fastCodes[inBuf[i]]
			length := uint32(fc.Length)
			bits := fc.Bits

			if bitCount == 64 {
				if err := writeWord(); err != nil {
					return fmt.Errorf("write failure while encoding '%s': %w", outPath, err)
				}
				accum = 0
				bitCount = 0
			}

			room := 64 - bitCount
			if length <= room {
				accum |= bits << (room - length)
				bitCount += length
			} else {
				rem := length - room
				accum |= bits >> rem
				if err := writeWord(); err != nil {
					return fmt.Errorf("write failure while encoding '%s': %w", outPath, err)
				}
				accum = bits << (64 - rem)
				bitCount = rem
			}
		}
		encoded += uint64(n)
		if errors.Is(readErr, io.EOF) {
			break
		}
		if readErr != nil {
			return fmt.Errorf("read error during pass 2 on '%s': %w", inPath, readErr)
		}
	}
	if encoded != hdr.OriginalSize {
		return fmt.Errorf("input file size changed during compression")
	}

	// Flush the register-local tail (whole bytes + zero-padded final
	// byte) exactly as C's bitwriter64_flush does from bw->accum.
	actualPadding, err := flushAccumTail(out, &accum, &bitCount)
	if err != nil {
		return fmt.Errorf("write failure while encoding '%s': %w", outPath, err)
	}
	if actualPadding != hdr.PaddingBits {
		return fmt.Errorf("internal padding calculation mismatch")
	}
	return nil
}

// flushAccumTail flushes whole bytes + one zero-padded final byte from
// a register-local accumulator, returning the 0..7 pad bits added. It is
// the tail of C's bitwriter64_flush, factored so encodeWithFastCodes can
// own its accumulator locals.
func flushAccumTail(out *bufio.Writer, accum *uint64, bitCount *uint32) (uint8, error) {
	var pad uint8
	for *bitCount >= 8 {
		b := byte(*accum >> 56)
		if err := out.WriteByte(b); err != nil {
			return 0, err
		}
		*accum <<= 8
		*bitCount -= 8
	}
	if *bitCount > 0 {
		pad = uint8(8 - *bitCount)
		b := byte(*accum >> 56)
		if err := out.WriteByte(b); err != nil {
			return 0, err
		}
		*accum = 0
		*bitCount = 0
	}
	return pad, nil
}

// writeU64BE writes val as eight big-endian bytes (the payload word
// order); it is the local spelling of C's put_u64_be into bw->buf.
func writeU64BE(out *bufio.Writer, val uint64) (int, error) {
	var b [8]byte
	b[0] = byte(val >> 56)
	b[1] = byte(val >> 48)
	b[2] = byte(val >> 40)
	b[3] = byte(val >> 32)
	b[4] = byte(val >> 24)
	b[5] = byte(val >> 16)
	b[6] = byte(val >> 8)
	b[7] = byte(val)
	return out.Write(b[:])
}

// decodeSingleSymbolFast decodes a single-symbol stream as bulk
// zero-bit runs: each output byte consumes one 0 bit and any 1 bit is
// corruption. It mirrors C's decode_single_symbol_fast.
func decodeSingleSymbolFast(br *bitstream.Reader64, out *bufio.Writer, symbol byte, totalBytes uint64, inPath, outPath string) error {
	outBuf := make([]byte, ioBufferSize)
	outPos := 0
	remaining := totalBytes

	for remaining > 0 {
		if br.BitsAvail() == 0 {
			br.Refill()
			if br.BitsAvail() == 0 {
				if br.HasIOError() {
					return fmt.Errorf("read error while decompressing '%s'", inPath)
				}
				return fmt.Errorf("unexpected EOF while decoding single-symbol stream")
			}
		}

		n := remaining
		if n > uint64(br.BitsAvail()) {
			n = uint64(br.BitsAvail())
		}
		space := uint64(ioBufferSize - outPos)
		if n > space {
			n = space
		}

		if (br.Peek() >> (64 - uint32(n))) != 0 {
			return fmt.Errorf("corrupted bitstream in single-symbol payload")
		}
		br.Consume(uint32(n))

		for i := uint64(0); i < n; i++ {
			outBuf[outPos] = symbol
			outPos++
		}
		remaining -= n

		if outPos == ioBufferSize {
			if _, err := out.Write(outBuf[:outPos]); err != nil {
				return fmt.Errorf("write failure on '%s': %w", outPath, err)
			}
			outPos = 0
		}
	}

	if outPos > 0 {
		if _, err := out.Write(outBuf[:outPos]); err != nil {
			return fmt.Errorf("failed to flush decoded output to '%s': %w", outPath, err)
		}
	}
	return nil
}
