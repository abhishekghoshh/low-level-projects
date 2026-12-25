// Package engine holds the pluggable codec engines (v1, v2, v3) and the
// registry mirroring C's HuffEngine (engine.c / engine_v1.c / engine_v2.c /
// engine_v3.c).
//
// Each engine declares the container format it writes (HUF1 for v1/v2,
// HUF2 for v3). The shared driver in internal/ops owns the container
// pipeline (header prepare/write/validation, tree build, padding
// pre-computation, SHA-256 verification, partial-output cleanup); an
// engine supplies the three streaming callbacks:
//
//   - Analyze: Pass 1 (frequency table + size + SHA-256).
//   - EncodeStream: Pass 2 payload encoding.
//   - DecodeStream: payload decoding (the driver verifies clean-EOF
//     inside each decoder, exactly as in C).
//
// Compile-time plug in/out mirrors C's -DENABLE_ENGINE_VN=0 switches with
// Go build tags (see registry.go): build with -tags no_engine_v1 etc. to
// exclude an engine; the default falls back to the newest remaining
// registered engine. At least one engine must remain enabled. The v2/v3
// fast primitives live in fast64.go and are compiled whenever either fast
// engine is present, mirroring C's (ENABLE_ENGINE_V2 || v3) guards.
package engine

import (
	"bufio"
	"io"

	"huffzip/internal/header"
	"huffzip/internal/huffman"
)

// Engine is one pluggable codec: name, description, container format, and
// the analyze/encode/decode callbacks. It mirrors C's HuffEngine struct.
// Root is non-nil for HUF1 encode/decode and nil for HUF2 decode (v3 is
// treeless); hdr carries the validated header (freq for HUF1, code
// lengths for HUF2).
type Engine struct {
	Name          string
	Description   string
	FormatVersion byte
	Analyze       func(r io.Reader, freq *[huffman.MaxSymbols]uint64) (size uint64, sum [32]byte, err error)
	EncodeStream  func(in io.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error
	DecodeStream  func(in *bufio.Reader, out *bufio.Writer, root *huffman.Node, hdr *header.Header, inPath, outPath string) error
}

// MaxEngines is the registry capacity (mirrors C's MAX_ENGINES): v4 and
// beyond plug in without touching callers.
const MaxEngines = 16

// LutBits is the LUT width in bits (12 → 4096 entries × 2 bytes = 8 KiB),
// mirroring C's V2_LUT_BITS.
const LutBits = 12

// LutSize is the number of LUT entries (1<<LutBits), mirroring V2_LUT_SIZE.
const LutSize = 1 << LutBits

// FastCode is the L1-resident packed code (16 bytes × 256 = 4 KiB table),
// mirroring C's FastCode. Bits is LSB-aligned (code value in the low
// Length bits); Length 1..64 is the fast path, 0 marks rare codes longer
// than 64 bits (handled via the full huffman.Code table).
type FastCode struct {
	Bits   uint64
	Length uint8
}

// LutEntry is a 2-byte LUT slot: Len > 0 decodes directly; Len == 0 falls
// back to the flat tree (v2) or the canonical slow path (v3). It mirrors
// C's LutEntry.
type LutEntry struct {
	Symbol byte
	Len    uint8
}

// FlatNode is a cache-friendly flat tree node (index-based, no pointer
// chasing), mirroring C's FlatNode.
type FlatNode struct {
	Left   int16
	Right  int16
	Symbol byte
	IsLeaf uint8
}

// CanonicalTable holds the canonical decode tables derived purely from
// code lengths: first code and symbol index per length, counts per
// length, and symbols sorted by (length, symbol). It mirrors C's
// CanonicalTable.
type CanonicalTable struct {
	FirstCode  [header.MaxCodeBits + 1]uint64
	BlCount    [header.MaxCodeBits + 1]uint16
	FirstSym   [header.MaxCodeBits + 1]uint16
	SortedSyms [huffman.MaxSymbols]byte
	MaxLen     uint8
}

// BuildFastCodes packs Huffman codes into FastCodes (DFS, left=0/right=1).
// A nil root yields an all-zero table and maxLen 0; a lone leaf yields
// Bits=0, Length=1. It mirrors C's build_fast_codes.
func BuildFastCodes(root *huffman.Node) (codes [huffman.MaxSymbols]FastCode, maxLen uint16) {
	if root == nil {
		return codes, 0
	}
	if root.IsLeaf {
		codes[root.Symbol].Bits = 0
		codes[root.Symbol].Length = 1
		return codes, 1
	}
	buildFastCodesRec(root, &codes, 0, 0, &maxLen)
	return codes, maxLen
}

// buildFastCodesRec is the DFS packing step: at a leaf it records the
// LSB-aligned prefix when depth ≤ 64 (otherwise the slow-only marker).
func buildFastCodesRec(node *huffman.Node, out *[huffman.MaxSymbols]FastCode, curBits uint64, depth uint16, maxLen *uint16) {
	if node.IsLeaf {
		if depth > *maxLen {
			*maxLen = depth
		}
		if depth <= 64 {
			out[node.Symbol].Bits = curBits
			out[node.Symbol].Length = uint8(depth)
		} else {
			out[node.Symbol].Bits = 0
			out[node.Symbol].Length = 0 // Handled via slow codes.
		}
		return
	}
	var nextLeft, nextRight uint64
	if depth < 64 {
		nextLeft = curBits << 1
		nextRight = (curBits << 1) | 1
	}
	buildFastCodesRec(node.Left, out, nextLeft, depth+1, maxLen)
	buildFastCodesRec(node.Right, out, nextRight, depth+1, maxLen)
}

// BuildFlatTree flattens a Huffman tree into a contiguous FlatNode array
// (index 0 = root). A nil root yields a zeroed array. It mirrors C's
// build_flat_tree.
func BuildFlatTree(root *huffman.Node) [huffman.MaxTreeNodes]FlatNode {
	var out [huffman.MaxTreeNodes]FlatNode
	if root == nil {
		return out
	}
	nextIdx := uint16(0)
	buildFlatTreeRec(root, &out, &nextIdx)
	return out
}

// buildFlatTreeRec assigns the next flat index to node, recursing
// left then right, and returns the assigned index.
func buildFlatTreeRec(node *huffman.Node, out *[huffman.MaxTreeNodes]FlatNode, nextIdx *uint16) int16 {
	idx := int16(*nextIdx)
	*nextIdx++
	if node.IsLeaf {
		out[idx].Left = -1
		out[idx].Right = -1
		out[idx].Symbol = node.Symbol
		out[idx].IsLeaf = 1
		return idx
	}
	out[idx].Symbol = 0
	out[idx].IsLeaf = 0
	out[idx].Left = buildFlatTreeRec(node.Left, out, nextIdx)
	out[idx].Right = buildFlatTreeRec(node.Right, out, nextIdx)
	return idx
}

// FillLUT fills the 12-bit lookup table from a tree. Leaves at depth ≤12
// replicate their entry over every suffix; deeper subtrees keep Len=0
// slots (flat fallback). It mirrors C's fill_lut.
func FillLUT(root *huffman.Node) [LutSize]LutEntry {
	var lut [LutSize]LutEntry
	if root == nil {
		return lut
	}
	if root.IsLeaf {
		// Lone symbol: code is the single bit 0; every slot whose top bit
		// is 0 decodes (len 1). Slots with top bit 1 stay len=0 and will
		// be rejected by the flat walk's EOF/bit checks exactly as v1
		// rejects a 1 bit here.
		for i := 0; i < LutSize; i++ {
			if (i >> (LutBits - 1)) == 0 {
				lut[i].Symbol = root.Symbol
				lut[i].Len = 1
			}
		}
		return lut
	}
	fillLUTRec(root, &lut, 0, 0)
	return lut
}

// fillLUTRec is the DFS filling step: at a leaf it replicates the entry
// over all suffixes; at depth 12 with no leaf it leaves Len=0 slots.
func fillLUTRec(node *huffman.Node, lut *[LutSize]LutEntry, prefix uint32, depth uint8) {
	if node.IsLeaf {
		shift := LutBits - depth
		base := prefix << shift
		count := uint32(1) << shift
		e := LutEntry{Symbol: node.Symbol, Len: depth}
		for i := uint32(0); i < count; i++ {
			lut[base+i] = e
		}
		return
	}
	if depth == LutBits {
		return // Leaves slot len=0 so decoder falls back to flat tree.
	}
	fillLUTRec(node.Left, lut, prefix<<1, depth+1)
	fillLUTRec(node.Right, lut, (prefix<<1)|1, depth+1)
}

// BuildCanonicalTable builds canonical tables (and optionally packed
// encoder codes) from dense code lengths. Canonical order: (length
// ascending, symbol ascending); code starts at 0, increments per symbol,
// shifts left between lengths. It mirrors C's build_canonical_table.
func BuildCanonicalTable(codeLengths *[huffman.MaxSymbols]uint8) (canon CanonicalTable, fast *[huffman.MaxSymbols]FastCode) {
	fc := makeFastCodes()
	canon = buildCanonical(codeLengths, fc)
	return canon, fc
}

func makeFastCodes() *[huffman.MaxSymbols]FastCode {
	return new([huffman.MaxSymbols]FastCode)
}

// buildCanonical is the shared worker: when outFast is non-nil it also
// fills packed encoder codes.
func buildCanonical(codeLengths *[huffman.MaxSymbols]uint8, outFast *[huffman.MaxSymbols]FastCode) CanonicalTable {
	var canon CanonicalTable
	if outFast != nil {
		*outFast = [huffman.MaxSymbols]FastCode{}
	}

	for s := 0; s < huffman.MaxSymbols; s++ {
		length := codeLengths[s]
		if length > 0 {
			canon.BlCount[length]++
			if length > canon.MaxLen {
				canon.MaxLen = length
			}
		}
	}

	var symOff uint16
	var writePos [header.MaxCodeBits + 1]uint16
	for length := 1; int(length) <= int(canon.MaxLen); length++ {
		canon.FirstSym[length] = symOff
		writePos[length] = symOff
		symOff += canon.BlCount[length]
	}

	var code uint64
	for length := 1; int(length) <= int(canon.MaxLen); length++ {
		canon.FirstCode[length] = code
		code = (code + uint64(canon.BlCount[length])) << 1
	}

	nextCode := canon.FirstCode
	for s := 0; s < huffman.MaxSymbols; s++ {
		length := codeLengths[s]
		if length > 0 {
			canon.SortedSyms[writePos[length]] = byte(s)
			writePos[length]++
			if outFast != nil {
				outFast[s].Bits = nextCode[length]
				nextCode[length]++
				outFast[s].Length = length
			}
		}
	}
	return canon
}

// BuildCanonicalTableOnly builds canonical decode tables without packed
// encoder codes (the decode-side spelling, mirroring a NULL out_fast_codes
// in C).
func BuildCanonicalTableOnly(codeLengths *[huffman.MaxSymbols]uint8) CanonicalTable {
	return buildCanonical(codeLengths, nil)
}

// FillCanonicalLUT fills the 12-bit LUT from canonical tables. Slots for
// codes longer than 12 bits keep Len=0 (treeless slow path). It mirrors
// C's fill_canonical_lut.
func FillCanonicalLUT(canon *CanonicalTable) [LutSize]LutEntry {
	var lut [LutSize]LutEntry
	lutMax := canon.MaxLen
	if lutMax > LutBits {
		lutMax = LutBits
	}
	for length := uint8(1); length <= lutMax; length++ {
		shift := LutBits - length
		count := uint32(1) << shift
		symIdx := canon.FirstSym[length]
		c := canon.FirstCode[length]
		for k := uint16(0); k < canon.BlCount[length]; k++ {
			base := uint32(c << shift)
			e := LutEntry{Symbol: canon.SortedSyms[symIdx+k], Len: length}
			for j := uint32(0); j < count; j++ {
				lut[base+j] = e
			}
			c++
		}
	}
	return lut
}
