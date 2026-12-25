// Package header implements the .huf archive header for both container
// formats — HUF1 (frequency table) and HUF2 (canonical code lengths) —
// with strict validation on read.
//
// Both formats share the fixed 48-byte prefix: magic "HUF1"/"HUF2" (4 B),
// version (1 B), padding_bits (1 B), symbol_count u16 LE (2 B),
// original_size u64 LE (8 B), SHA-256 digest (32 B). Only the variable
// codec_meta after it differs: HUF1 stores one 9-byte (symbol, freq)
// entry per present symbol in ascending order (48 + 9·N ≤ 2352 bytes);
// HUF2 stores a dense code_lengths[256] array (304 bytes total, or 48
// bytes for an empty file). All integers are little-endian via
// internal/util, never struct aliasing. The layout is byte-identical to
// header.c in the C version (see docs/02-file-format.md).
package header

import (
	"bufio"
	"crypto/sha256"
	"errors"
	"fmt"
	"io"

	"huffzip/internal/huffman"
	"huffzip/internal/util"
)

// Container format constants. Magic/Version identify the formats;
// FixedSize is the exact size of the fixed header block in bytes;
// MaxCodeBits caps HUF2 code lengths (the 64-bit reader refill guarantees
// at least 57 bits before EOF, so 56-bit codes always fit the window).
const (
	Magic          = "HUF1" // Legacy HUF1 magic.
	MagicV1        = "HUF1"
	MagicV2        = "HUF2"
	Version        = 1 // Legacy alias: HUF1 on-disk version (see FmtHUF1).
	FmtHUF1        = 1 // Container format: frequency-table header (48 + 9·N).
	FmtHUF2        = 2 // Container format: canonical code-length header (48 + 256, or 48 empty).
	MaxCodeBits    = 56
	FixedSize      = 48  // 4 magic + 1 ver + 1 pad + 2 count + 8 size + 32 sha256.
	HUF2HeaderSize = 304 // FixedSize + 256 code lengths.
)

// ErrInvalidArchive marks every header validation failure (bad magic,
// version mismatch, corrupt fields, truncated tables, Kraft violations).
// Callers wrap it with a specific message; tests distinguish validation
// failures from I/O failures with errors.Is.
var ErrInvalidArchive = errors.New("invalid huffman archive")

// Header is the unified in-memory mirror of the on-disk header plus
// format metadata, mirroring the C HuffHeader struct. Freq is HUF1 on
// disk and the Pass-1 counts in RAM during compression; CodeLengths is
// HUF2 on disk (0 = absent, 1..56).
type Header struct {
	Version       byte // Legacy alias of FormatVersion.
	FormatVersion byte // FmtHUF1 or FmtHUF2.
	PaddingBits   byte
	SymbolCount   uint16
	OriginalSize  uint64
	SHA256        [sha256.Size]byte
	Freq          [huffman.MaxSymbols]uint64
	CodeLengths   [huffman.MaxSymbols]uint8
}

// FormatName returns the display name ("HUF1"/"HUF2"/"UNKNOWN") for a
// container format constant, mirroring C's huff_format_name.
func FormatName(fmt byte) string {
	switch fmt {
	case FmtHUF1:
		return "HUF1"
	case FmtHUF2:
		return "HUF2"
	default:
		return "UNKNOWN"
	}
}

// ByteSize returns the on-disk header size for hdr's format: 48 + 9·N for
// HUF1, 304 (or 48 for an empty file) for HUF2. It mirrors C's
// huff_header_byte_size.
func ByteSize(hdr *Header) uint64 {
	if hdr == nil {
		return FixedSize
	}
	if hdr.FormatVersion == FmtHUF1 {
		return FixedSize + 9*uint64(hdr.SymbolCount)
	}
	if hdr.FormatVersion == FmtHUF2 {
		if hdr.OriginalSize > 0 {
			return FixedSize + huffman.MaxSymbols
		}
		return FixedSize
	}
	return FixedSize
}

// PrepareHeader fills the on-disk metadata (code lengths for HUF2) and
// the pre-computed padding_bits, and returns the exact payload byte
// count. It mirrors C's huff_prepare_header:
//
//   - HUF1 lengths come from huffman.GenerateCodes.
//   - HUF2 lengths come from tree depths (via huffman.ExtractDepths);
//     a lone leaf gets length 1, and depths over MaxCodeBits are clamped
//     by huffman.LimitCodeLengths with exact Kraft equality restored.
//     The limited lengths are copied into hdr.CodeLengths.
//
// The padding math is overflow-safe (mod-8 accumulation), identical to C.
func PrepareHeader(hdr *Header, root *huffman.Node) (payloadBytes uint64, err error) {
	hdr.PaddingBits = 0
	hdr.Version = hdr.FormatVersion

	if hdr.OriginalSize == 0 {
		return 0, nil
	}
	if root == nil {
		return 0, fmt.Errorf("internal header preparation without a tree")
	}

	var lengths [huffman.MaxSymbols]uint16

	if hdr.FormatVersion == FmtHUF1 {
		codes := huffman.GenerateCodes(root)
		for s := 0; s < huffman.MaxSymbols; s++ {
			lengths[s] = codes[s].Length
		}
	} else if hdr.FormatVersion == FmtHUF2 {
		if root.IsLeaf {
			lengths[root.Symbol] = 1
		} else {
			var maxDepth uint16
			huffman.ExtractDepths(root, &lengths, 0, &maxDepth)
			if maxDepth > MaxCodeBits {
				huffman.LimitCodeLengths(&lengths, &hdr.Freq, MaxCodeBits)
			}
		}
		for s := 0; s < huffman.MaxSymbols; s++ {
			hdr.CodeLengths[s] = uint8(lengths[s])
		}
	} else {
		return 0, fmt.Errorf("unsupported format version %d", hdr.FormatVersion)
	}

	var totalBitsMod8 uint64
	var bitAcc uint64
	for s := 0; s < huffman.MaxSymbols; s++ {
		if hdr.Freq[s] > 0 {
			totalBitsMod8 = (totalBitsMod8 + (hdr.Freq[s]%8)*uint64(lengths[s]%8)) % 8
			payloadBytes += (hdr.Freq[s] / 8) * uint64(lengths[s])
			bitAcc += (hdr.Freq[s] % 8) * uint64(lengths[s])
		}
	}
	payloadBytes += (bitAcc + 7) / 8
	if totalBitsMod8 != 0 {
		hdr.PaddingBits = uint8(8 - totalBitsMod8)
	}
	return payloadBytes, nil
}

// Write serializes the fixed 48-byte header followed by the format's
// codec_meta (HUF1 frequency entries, or the HUF2 dense code-length
// table for non-empty files) to w. The writer is buffered by the caller;
// flush errors surface there. It mirrors C's write_header.
func Write(w io.Writer, hdr *Header) error {
	var fixed [FixedSize]byte
	if hdr.FormatVersion == FmtHUF1 {
		copy(fixed[0:4], MagicV1)
	} else if hdr.FormatVersion == FmtHUF2 {
		copy(fixed[0:4], MagicV2)
	} else {
		return fmt.Errorf("unknown container format %d", hdr.FormatVersion)
	}
	fixed[4] = hdr.FormatVersion
	fixed[5] = hdr.PaddingBits
	util.PutUint16LE(fixed[6:8], hdr.SymbolCount)
	util.PutUint64LE(fixed[8:16], hdr.OriginalSize)
	copy(fixed[16:48], hdr.SHA256[:])

	if _, err := w.Write(fixed[:]); err != nil {
		return fmt.Errorf("failed to write archive header: %w", err)
	}

	if hdr.FormatVersion == FmtHUF1 {
		var entry [9]byte
		for s := 0; s < huffman.MaxSymbols; s++ {
			if hdr.Freq[s] > 0 {
				entry[0] = byte(s)
				util.PutUint64LE(entry[1:9], hdr.Freq[s])
				if _, err := w.Write(entry[:]); err != nil {
					return fmt.Errorf("failed to write frequency table: %w", err)
				}
			}
		}
	} else if hdr.FormatVersion == FmtHUF2 {
		if hdr.OriginalSize > 0 {
			if _, err := w.Write(hdr.CodeLengths[:]); err != nil {
				return fmt.Errorf("failed to write code-length table: %w", err)
			}
		}
	}
	return nil
}

// Read reads and strictly validates the header + codec_meta from r
// (positioned at the header offset), dispatching on the magic. It
// cross-checks the version byte against the magic, then applies the
// format's strict meta checks. It mirrors C's read_header:
//
//   - HUF1: ascending unique symbols, non-zero frequencies, overflow-safe
//     summation, sum(freq) == original_size.
//   - HUF2: lengths <= MaxCodeBits, nonzero count == symbol_count,
//     single-symbol length must be 1, exact integer Kraft equality
//     sum(2^(56-L)) == 2^56 (incomplete/over-subscribed rejected).
//
// Any violation returns an error wrapping ErrInvalidArchive.
func Read(r *bufio.Reader) (*Header, error) {
	hdr := &Header{}

	var fixed [FixedSize]byte
	if _, err := io.ReadFull(r, fixed[:]); err != nil {
		if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
			return nil, fmt.Errorf("%w (header too short)", ErrInvalidArchive)
		}
		return nil, fmt.Errorf("i/o failure reading archive header: %w", err)
	}

	var expectedVer byte
	switch string(fixed[0:4]) {
	case MagicV1:
		expectedVer = FmtHUF1
	case MagicV2:
		expectedVer = FmtHUF2
	default:
		return nil, fmt.Errorf("%w (bad magic bytes)", ErrInvalidArchive)
	}

	hdr.FormatVersion = fixed[4]
	if hdr.FormatVersion != expectedVer {
		return nil, fmt.Errorf("%w (magic/version mismatch: expected version %d, found %d)", ErrInvalidArchive, expectedVer, hdr.FormatVersion)
	}
	hdr.Version = hdr.FormatVersion

	hdr.PaddingBits = fixed[5]
	if hdr.PaddingBits > 7 {
		return nil, fmt.Errorf("%w (invalid padding_bits=%d)", ErrInvalidArchive, hdr.PaddingBits)
	}

	hdr.SymbolCount = util.GetUint16LE(fixed[6:8])
	if hdr.SymbolCount > huffman.MaxSymbols {
		return nil, fmt.Errorf("%w (symbol_count=%d exceeds 256)", ErrInvalidArchive, hdr.SymbolCount)
	}

	hdr.OriginalSize = util.GetUint64LE(fixed[8:16])
	copy(hdr.SHA256[:], fixed[16:48])

	if (hdr.SymbolCount == 0 && hdr.OriginalSize != 0) ||
		(hdr.SymbolCount != 0 && hdr.OriginalSize == 0) {
		return nil, fmt.Errorf("%w (symbol_count inconsistent with original_size)", ErrInvalidArchive)
	}

	if hdr.OriginalSize == 0 && hdr.PaddingBits != 0 {
		return nil, fmt.Errorf("%w (non-zero padding for empty file)", ErrInvalidArchive)
	}

	if hdr.FormatVersion == FmtHUF1 {
		if err := readHUF1Meta(r, hdr); err != nil {
			return nil, err
		}
	} else {
		if err := readHUF2Meta(r, hdr); err != nil {
			return nil, err
		}
	}
	return hdr, nil
}

// readHUF1Meta reads and strictly validates the HUF1 frequency table.
func readHUF1Meta(r *bufio.Reader, hdr *Header) error {
	prevSymbol := -1
	var freqSum uint64
	var entry [9]byte
	for i := uint16(0); i < hdr.SymbolCount; i++ {
		if _, err := io.ReadFull(r, entry[:]); err != nil {
			return fmt.Errorf("%w (truncated or unreadable frequency table)", ErrInvalidArchive)
		}
		sym := entry[0]
		freq := util.GetUint64LE(entry[1:9])

		if int(sym) <= prevSymbol {
			return fmt.Errorf("%w (unsorted or duplicate symbol in frequency table)", ErrInvalidArchive)
		}
		if freq == 0 {
			return fmt.Errorf("%w (zero frequency entry in frequency table)", ErrInvalidArchive)
		}
		if freq > ^uint64(0)-freqSum {
			return fmt.Errorf("%w (frequency sum overflow)", ErrInvalidArchive)
		}

		hdr.Freq[sym] = freq
		freqSum += freq
		prevSymbol = int(sym)
	}

	if freqSum != hdr.OriginalSize {
		return fmt.Errorf("%w (frequency sum %d != original_size %d)", ErrInvalidArchive, freqSum, hdr.OriginalSize)
	}
	return nil
}

// readHUF2Meta reads and strictly validates the HUF2 code-length table,
// including exact Kraft equality for tables with two or more symbols.
func readHUF2Meta(r *bufio.Reader, hdr *Header) error {
	if hdr.OriginalSize == 0 {
		return nil // Empty file carries no code-length table.
	}

	if _, err := io.ReadFull(r, hdr.CodeLengths[:]); err != nil {
		return fmt.Errorf("%w (truncated or unreadable code-length table)", ErrInvalidArchive)
	}

	activeCount := 0
	var singleLen uint8
	for s := 0; s < huffman.MaxSymbols; s++ {
		length := hdr.CodeLengths[s]
		if length > MaxCodeBits {
			return fmt.Errorf("%w (symbol %d length %d exceeds max %d)", ErrInvalidArchive, s, length, MaxCodeBits)
		}
		if length > 0 {
			activeCount++
			singleLen = length
		}
	}

	if uint16(activeCount) != hdr.SymbolCount {
		return fmt.Errorf("%w (active symbols %d != header symbol_count %d)", ErrInvalidArchive, activeCount, hdr.SymbolCount)
	}

	if activeCount == 1 {
		if singleLen != 1 {
			return fmt.Errorf("%w (single-symbol code length must be 1)", ErrInvalidArchive)
		}
		return nil
	}

	// Verify exact Kraft equality: sum(2^(56 - len)) == 2^56.
	target := uint64(1) << MaxCodeBits
	var kraftSum uint64
	for s := 0; s < huffman.MaxSymbols; s++ {
		length := hdr.CodeLengths[s]
		if length > 0 {
			weight := uint64(1) << (MaxCodeBits - length)
			if weight > target-kraftSum {
				return fmt.Errorf("%w (over-subscribed Kraft sum)", ErrInvalidArchive)
			}
			kraftSum += weight
		}
	}
	if kraftSum != target {
		return fmt.Errorf("%w (incomplete canonical prefix tree)", ErrInvalidArchive)
	}
	return nil
}
