//go:build !no_engine_v3

// Engine v3 — canonical Huffman (HUF2 container, treeless decode), the
// Go port of C's engine_v3.c. Writes compact HUF2 archives (fixed
// 48-byte prefix + dense code_lengths[256]); decoding never allocates a
// Huffman tree: ≤12-bit codes hit the LUT, 13..56-bit codes use the
// canonical range slow path. Reuses v2's 4-way analyze + 64-bit
// accumulator via the shared helpers (fast64.go). Plug out with
// -tags no_engine_v3 (see registry.go).
package engine

import (
	"bufio"
	"fmt"
	"io"

	"huffzip/internal/bitstream"
	"huffzip/internal/digest"
	"huffzip/internal/header"
	"huffzip/internal/huffman"
)

// v3Analyze delegates to the shared 4-way analyzer.
func v3Analyze(r io.Reader, freq *[huffman.MaxSymbols]uint64) (uint64, [32]byte, error) {
	return digest.AnalyzeV2(r, freq)
}

// EngineV3 is the canonical engine instance (HUF2).
var EngineV3 = &Engine{
	Name:          "v3",
	Description:   "Canonical Huffman (compact HUF2 header, 64-bit accum, treeless LUT decode)",
	FormatVersion: header.FmtHUF2,
	Analyze:       v3Analyze,
	EncodeStream:  v3EncodeStream,
	DecodeStream:  v3DecodeStream,
}

// registerBuiltinV3 registers EngineV3 unless plugged out.
func registerBuiltinV3() { RegisterEngine(EngineV3) }

// v3EncodeStream encodes via canonical packed codes (derived strictly
// from hdr.CodeLengths; root is unused for the payload). All HUF2 codes
// are ≤56 bits, so the packed fast path always applies.
func v3EncodeStream(in io.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error {
	_ = root // Codes derive from hdr.CodeLengths (root only measured depths).

	_, fastCodes := BuildCanonicalTable(&hdr.CodeLengths)

	if hdr.SymbolCount == 1 {
		return encodeSingleSymbolFast(in, out, hdr, inPath, outPath)
	}
	return encodeWithFastCodes(in, out, fastCodes, hdr, inPath, outPath)
}

// v3DecodeStream decodes treelessly: 12-bit LUT fast path plus canonical
// range slow path for 13..56-bit codes. Root is always nil for HUF2.
func v3DecodeStream(in *bufio.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error {
	_ = root // HUF2 is treeless on decode.

	br := bitstream.NewReader64(in)
	outBuf := make([]byte, ioBufferSize)
	outPos := 0

	if hdr.OriginalSize > 0 {
		canon := BuildCanonicalTableOnly(&hdr.CodeLengths)

		if hdr.SymbolCount == 1 {
			onlySym := canon.SortedSyms[0]
			if err := decodeSingleSymbolFast(br, out, onlySym, hdr.OriginalSize, inPath, outPath); err != nil {
				return err
			}
		} else {
			lut := FillCanonicalLUT(&canon)

			for i := uint64(0); i < hdr.OriginalSize; i++ {
				if br.BitsAvail() < LutBits && !br.IsEOF() {
					br.Refill()
				}
				if br.BitsAvail() == 0 {
					if br.HasIOError() {
						return fmt.Errorf("read error while decompressing '%s'", inPath)
					}
					return fmt.Errorf("unexpected EOF at byte %d of %d", i, hdr.OriginalSize)
				}

				idx := uint32(br.Peek() >> (64 - LutBits))
				e := lut[idx]
				var outByte byte

				if e.Len != 0 {
					if uint32(e.Len) > br.BitsAvail() {
						if br.HasIOError() {
							return fmt.Errorf("read error while decompressing '%s'", inPath)
						}
						return fmt.Errorf("unexpected EOF at byte %d of %d", i, hdr.OriginalSize)
					}
					br.Consume(uint32(e.Len))
					outByte = e.Symbol
				} else {
					// Treeless canonical decode for codes in 13..56 bits.
					if br.BitsAvail() < uint32(canon.MaxLen) && !br.IsEOF() {
						br.Refill()
					}

					matched := false
					for length := uint8(LutBits + 1); length <= canon.MaxLen; length++ {
						if uint32(length) > br.BitsAvail() {
							break
						}
						if canon.BlCount[length] == 0 {
							continue
						}
						val := br.Peek() >> (64 - uint32(length))
						if val >= canon.FirstCode[length] &&
							(val-canon.FirstCode[length]) < uint64(canon.BlCount[length]) {
							symPos := int(canon.FirstSym[length]) + int(val-canon.FirstCode[length])
							outByte = canon.SortedSyms[symPos]
							br.Consume(uint32(length))
							matched = true
							break
						}
					}

					if !matched {
						if br.HasIOError() {
							return fmt.Errorf("read error while decompressing '%s'", inPath)
						}
						return fmt.Errorf("unexpected EOF at byte %d of %d", i, hdr.OriginalSize)
					}
				}

				outBuf[outPos] = outByte
				outPos++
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
		}
	}

	if err := br.VerifyCleanEOF64(hdr.PaddingBits); err != nil {
		return err
	}
	return nil
}
