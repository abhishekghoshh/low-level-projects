//go:build !no_engine_v2

// Engine v2 — optimized HUF1 codec (4-way histogram, packed FastCode
// codes, 64-bit accumulator writer/reader, 12-bit LUT + flat fallback
// tree, single-symbol bulk path), the Go port of C's engine_v2.c.
// Output is byte-identical HUF1 to v1. Plug out with -tags no_engine_v2
// (see registry.go); the fast primitives in fast64.go/this file's shared
// helpers are also needed by v3, so the builders (BuildFastCodes, FillLUT,
// …) live in engine.go unconditionally, mirroring C's
// (ENABLE_ENGINE_V2 || v3) guards.
package engine

import (
	"bufio"
	"errors"
	"fmt"
	"io"

	"huffzip/internal/bitstream"
	"huffzip/internal/digest"
	"huffzip/internal/header"
	"huffzip/internal/huffman"
)

// v2Analyze is Pass 1 with the 4-way interleaved histogram analyzer.
func v2Analyze(r io.Reader, freq *[huffman.MaxSymbols]uint64) (uint64, [32]byte, error) {
	return digest.AnalyzeV2(r, freq)
}

// EngineV2 is the optimized engine instance (HUF1).
var EngineV2 = &Engine{
	Name:          "v2",
	Description:   "64-bit accumulator, packed codes, 4-way histogram & 12-bit flat LUT",
	FormatVersion: header.FmtHUF1,
	Analyze:       v2Analyze,
	EncodeStream:  v2EncodeStream,
	DecodeStream:  v2DecodeStream,
}

// registerBuiltinV2 registers EngineV2 unless plugged out.
func registerBuiltinV2() { RegisterEngine(EngineV2) }

// v2EncodeStream is Pass 2: three shapes — single-symbol bulk zeros;
// all-codes-≤64 register-local hot loop; rare >64-bit trees mixing packed
// codes with the full per-bit fallback table. Output bytes are identical
// to v1.
func v2EncodeStream(in io.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error {
	fastCodes, maxLen := BuildFastCodes(root)
	bw := bitstream.NewWriter64(out)

	if root != nil && root.IsLeaf {
		return encodeSingleSymbolFast(in, out, hdr, inPath, outPath)
	}

	if maxLen <= 64 {
		return encodeWithFastCodes(in, out, &fastCodes, hdr, inPath, outPath)
	}

	// Rare pathological tree (>64-bit codes): mix packed fast & full codes.
	slowCodes := huffman.GenerateCodes(root)
	inBuf := make([]byte, ioBufferSize)
	var encoded uint64
	for {
		n, readErr := in.Read(inBuf)
		for i := 0; i < n; i++ {
			sym := inBuf[i]
			fc := fastCodes[sym]
			if fc.Length != 0 {
				if err := bw.WriteBits(fc.Bits, uint32(fc.Length)); err != nil {
					return fmt.Errorf("write failure while encoding '%s': %w", outPath, err)
				}
			} else {
				sc := &slowCodes[sym]
				for b := uint16(0); b < sc.Length; b++ {
					if err := bw.WriteBits(uint64(sc.Bits[b]), 1); err != nil {
						return fmt.Errorf("write failure while encoding '%s': %w", outPath, err)
					}
				}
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
	actualPadding, err := bw.Flush()
	if err != nil {
		return fmt.Errorf("failed to flush final bitstream bytes: %w", err)
	}
	if actualPadding != hdr.PaddingBits {
		return fmt.Errorf("internal padding calculation mismatch (v2)")
	}
	return nil
}

// v2DecodeStream decodes via the 12-bit LUT fast path with the
// contiguous flat-array fallback walk for longer codes, then verifies
// clean-EOF. Single-symbol payloads use the bulk zero-bit checker.
func v2DecodeStream(in *bufio.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error {
	br := bitstream.NewReader64(in)
	outBuf := make([]byte, ioBufferSize)
	outPos := 0

	if hdr.OriginalSize > 0 {
		if root != nil && root.IsLeaf {
			if err := decodeSingleSymbolFast(br, out, root.Symbol, hdr.OriginalSize, inPath, outPath); err != nil {
				return err
			}
		} else {
			lut := FillLUT(root)
			flat := BuildFlatTree(root)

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
					// Rare code > 12 bits: walk the flat node array.
					nodeIdx := int16(0)
					for flat[nodeIdx].IsLeaf == 0 {
						if br.BitsAvail() == 0 {
							br.Refill()
							if br.BitsAvail() == 0 {
								if br.HasIOError() {
									return fmt.Errorf("read error while decompressing '%s'", inPath)
								}
								return fmt.Errorf("unexpected EOF at byte %d of %d", i, hdr.OriginalSize)
							}
						}
						bit := byte(br.Peek() >> 63)
						br.Consume(1)
						if bit == 0 {
							nodeIdx = flat[nodeIdx].Left
						} else {
							nodeIdx = flat[nodeIdx].Right
						}
						if nodeIdx < 0 || nodeIdx >= huffman.MaxTreeNodes {
							return fmt.Errorf("corrupted flat huffman traversal state")
						}
					}
					outByte = flat[nodeIdx].Symbol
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
		}

		if outPos > 0 {
			if _, err := out.Write(outBuf[:outPos]); err != nil {
				return fmt.Errorf("failed to flush decoded output to '%s': %w", outPath, err)
			}
		}
	}

	if err := br.VerifyCleanEOF64(hdr.PaddingBits); err != nil {
		return err
	}
	return nil
}
