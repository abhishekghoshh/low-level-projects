//go:build !no_engine_v1

// Engine v1 — baseline HUF1 codec (bit-by-bit encode, pointer-tree
// decode), the Go port of C's engine_v1.c. It is the correctness
// reference: v2 emits byte-identical HUF1 archives. Plug out with
// -tags no_engine_v1 (see registry.go).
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

// v1Analyze is Pass 1 (single-table histogram + size + SHA-256 baseline).
func v1Analyze(r io.Reader, freq *[huffman.MaxSymbols]uint64) (uint64, [32]byte, error) {
	return digest.Analyze(r, freq)
}

// EngineV1 is the baseline engine instance (HUF1).
var EngineV1 = &Engine{
	Name:          "v1",
	Description:   "Baseline bit-by-bit codec with pointer-based tree decoder",
	FormatVersion: header.FmtHUF1,
	Analyze:       v1Analyze,
	EncodeStream:  v1EncodeStream,
	DecodeStream:  v1DecodeStream,
}

// registerBuiltinV1 registers EngineV1 unless plugged out (this file's
// build constraint guarantees presence when compiled).
func registerBuiltinV1() { RegisterEngine(EngineV1) }

// v1EncodeStream is Pass 2: per-bit encode loop over the full code table
// (the original bit-by-bit behavior).
func v1EncodeStream(in io.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error {
	codes := huffman.GenerateCodes(root)
	bitW := bitstream.NewWriter(out)

	inBuf := make([]byte, ioBufferSize)
	var encoded uint64
	for {
		n, readErr := in.Read(inBuf)
		for i := 0; i < n; i++ {
			c := &codes[inBuf[i]]
			if err := bitW.WriteCode(c.Bits[:c.Length]); err != nil {
				return fmt.Errorf("write failure while encoding '%s': %w", outPath, err)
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

	actualPadding, err := bitW.Flush()
	if err != nil {
		return fmt.Errorf("failed to flush final bitstream bytes: %w", err)
	}
	if actualPadding != hdr.PaddingBits {
		return fmt.Errorf("internal padding calculation mismatch (v1)")
	}
	return nil
}

// v1DecodeStream decodes by per-bit reads + heap-pointer tree walk (the
// original behavior), then verifies clean-EOF.
func v1DecodeStream(in *bufio.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error {
	bitR := bitstream.NewReader(in)
	outBuf := make([]byte, ioBufferSize)
	outPos := 0
	flushAt := func() error {
		if outPos == 0 {
			return nil
		}
		if _, err := out.Write(outBuf[:outPos]); err != nil {
			return fmt.Errorf("write failure on '%s': %w", outPath, err)
		}
		outPos = 0
		return nil
	}

	if hdr.OriginalSize > 0 {
		if root != nil && root.IsLeaf {
			// Single unique symbol: each decoded byte consumes one '0' bit.
			for i := uint64(0); i < hdr.OriginalSize; i++ {
				bit, err := bitR.ReadBit()
				if err != nil {
					if errors.Is(err, io.EOF) {
						return fmt.Errorf("unexpected EOF while decoding single-symbol stream")
					}
					return err
				}
				if bit != 0 {
					return fmt.Errorf("corrupted bitstream in single-symbol payload")
				}
				outBuf[outPos] = root.Symbol
				outPos++
				if outPos == ioBufferSize {
					if err := flushAt(); err != nil {
						return err
					}
				}
			}
		} else {
			for i := uint64(0); i < hdr.OriginalSize; i++ {
				curr := root
				for curr != nil && !curr.IsLeaf {
					bit, err := bitR.ReadBit()
					if err != nil {
						if errors.Is(err, bitstream.ErrIO) {
							return fmt.Errorf("read error while decompressing '%s': %w", inPath, err)
						}
						return fmt.Errorf("unexpected EOF at byte %d of %d", i, hdr.OriginalSize)
					}
					if bit == 0 {
						curr = curr.Left
					} else {
						curr = curr.Right
					}
					if curr == nil {
						return fmt.Errorf("corrupted huffman traversal state")
					}
				}
				if curr == nil {
					return fmt.Errorf("corrupted huffman traversal state")
				}
				outBuf[outPos] = curr.Symbol
				outPos++
				if outPos == ioBufferSize {
					if err := flushAt(); err != nil {
						return err
					}
				}
			}
		}
		if err := flushAt(); err != nil {
			return fmt.Errorf("failed to flush decoded output to '%s': %w", outPath, err)
		}
	}

	if err := bitR.VerifyCleanEOF(hdr.PaddingBits); err != nil {
		return err
	}
	return nil
}
