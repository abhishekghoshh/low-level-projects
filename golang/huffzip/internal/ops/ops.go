// Package ops implements the format-aware compress/decompress/verify
// driver mirroring compress.c in the C version.
//
// The shared container pipeline owns header preparation/write/validation,
// the deterministic tree build (HUF1 only on decode; both formats on
// compress, to measure lengths/codes), padding pre-computation, SHA-256
// verification, and partial-output cleanup. Hot paths are delegated to
// the selected engine (internal/engine). Compression writes the selected
// engine's container format (HUF1 for v1/v2, HUF2 for v3); decompression
// auto-detects HUF1/HUF2 from the header magic and picks the newest
// registered compatible engine, or fails cleanly when an explicitly
// selected engine's format mismatches the archive.
package ops

import (
	"bufio"
	"crypto/subtle"
	"fmt"
	"io"
	"os"

	"huffzip/internal/digest"
	"huffzip/internal/engine"
	"huffzip/internal/header"
	"huffzip/internal/huffman"
)

// ioBufferSize is the 64 KiB streaming chunk size, matching the C version's
// IO_BUFFER_SIZE. Output bytes are independent of chunk size.
const ioBufferSize = 64 * 1024

// Stdout is the destination for operation summaries. It is os.Stdout in
// production; tests may replace it to capture output. (The C version wrote
// summaries with printf directly to stdout.) It is a variable written only
// at startup / by tests before any concurrent use.
var Stdout io.Writer = os.Stdout

// Stderr is the destination for guidance diagnostics (engine format
// mismatch, no compatible registered engine). It defaults to os.Stderr;
// tests may replace it. It mirrors C's fprintf(stderr, ...) for the
// format-resolution errors.
var Stderr io.Writer = os.Stderr

// CompressFile compresses inputPath into a self-contained outputPath
// archive using the default engine (v3 when enabled, else the newest
// remaining registered engine). It is the back-compat wrapper mirroring
// C's compress_file.
func CompressFile(inputPath, outputPath string) error {
	e := engine.DefaultEngine()
	if e == nil {
		return fmt.Errorf("no compression engines registered (enable at least one)")
	}
	return CompressFileWithEngine(e, inputPath, outputPath)
}

// CompressFileWithEngine compresses with an explicit engine through the
// shared container driver. Pass 1 (engine Analyze) counts frequencies
// and hashes the input; the tree is built to measure lengths (HUF2) or
// codes (HUF1); the header (with pre-computed padding) is written before
// Pass 2 (engine EncodeStream). On any failure the partial output is
// removed.
func CompressFileWithEngine(e *engine.Engine, inputPath, outputPath string) error {
	if e == nil {
		return fmt.Errorf("no compression engine selected")
	}
	if inputPath == outputPath {
		return fmt.Errorf("input and output paths must be different")
	}

	in, err := os.Open(inputPath)
	if err != nil {
		return fmt.Errorf("cannot open input file '%s': %w", inputPath, err)
	}
	defer in.Close()

	var hdr header.Header
	hdr.FormatVersion = e.FormatVersion
	hdr.Version = e.FormatVersion

	// Pass 1 delegated to the active engine.
	size, sum, err := e.Analyze(bufio.NewReaderSize(in, ioBufferSize), &hdr.Freq)
	if err != nil {
		return err
	}
	hdr.OriginalSize = size
	hdr.SHA256 = sum

	var unique uint16
	for s := 0; s < huffman.MaxSymbols; s++ {
		if hdr.Freq[s] > 0 {
			unique++
		}
	}
	hdr.SymbolCount = unique

	root := huffman.Build(&hdr.Freq)

	payloadBytes, err := header.PrepareHeader(&hdr, root)
	if err != nil {
		return err
	}

	if _, err := in.Seek(0, io.SeekStart); err != nil {
		return fmt.Errorf("cannot rewind input file '%s' (must be a seekable file): %w", inputPath, err)
	}

	out, err := os.Create(outputPath)
	if err != nil {
		return fmt.Errorf("cannot open output file '%s': %w", outputPath, err)
	}
	ok := false
	defer func() {
		out.Close()
		if !ok {
			removePartial(outputPath)
		}
	}()

	bw := bufio.NewWriterSize(out, ioBufferSize)
	if err := header.Write(bw, &hdr); err != nil {
		return err
	}

	// Pass 2 delegated to the active engine (rewound input).
	if hdr.OriginalSize > 0 {
		if err := e.EncodeStream(in, bw, root, &hdr, inputPath, outputPath); err != nil {
			return err
		}
	}

	if err := bw.Flush(); err != nil {
		return fmt.Errorf("failed to finalize output file '%s': %w", outputPath, err)
	}
	if err := out.Close(); err != nil {
		return fmt.Errorf("failed to finalize output file '%s': %w", outputPath, err)
	}
	ok = true

	headerBytes := header.ByteSize(&hdr)
	compressedTotal := headerBytes + payloadBytes

	fmt.Fprintln(Stdout, "Compression complete!")
	fmt.Fprintf(Stdout, "  Engine / Format : %s [%s] (%s)\n", e.Name, header.FormatName(hdr.FormatVersion), e.Description)
	fmt.Fprintf(Stdout, "  Input file      : %s (%d bytes)\n", inputPath, hdr.OriginalSize)
	fmt.Fprintf(Stdout, "  Output file     : %s (%d bytes [header: %d, payload: %d])\n", outputPath, compressedTotal, headerBytes, payloadBytes)
	if hdr.OriginalSize > 0 {
		ratio := 100.0 * float64(compressedTotal) / float64(hdr.OriginalSize)
		fmt.Fprintf(Stdout, "  Size ratio      : %.2f%% of original\n", ratio)
	} else {
		fmt.Fprintln(Stdout, "  Note            : Empty input file compressed (metadata-only archive).")
	}
	fmt.Fprintf(Stdout, "  Original SHA-256: %s\n", digest.Hex(hdr.SHA256))
	return nil
}

// DecompressFile decompresses with auto engine selection (the
// back-compat wrapper mirroring C's decompress_file): the format is
// detected from the archive and the newest registered compatible engine
// decodes it.
func DecompressFile(compressedPath, outputPath string) error {
	return DecompressFileEx(nil, false, compressedPath, outputPath)
}

// DecompressFileWithEngine decompresses with an explicit engine in
// strict mode: the engine must speak the archive's format, else it
// fails cleanly with guidance and leaves no partial output.
func DecompressFileWithEngine(e *engine.Engine, compressedPath, outputPath string) error {
	return DecompressFileEx(e, true, compressedPath, outputPath)
}

// DecompressFileEx decompresses with explicit/auto engine resolution by
// format. It detects HUF1/HUF2 from the header magic. When strictMatch is
// true, requested must speak the archive's format (else a clean failure
// with guidance); when false, the newest registered engine for the
// detected format is auto-selected (requested is used if it already
// matches). A nil requested always auto-selects. HUF1 rebuilds its tree;
// HUF2 decodes treelessly (root == nil). Clean-EOF is verified inside
// the engine, then the restored file is independently hashed. Partial
// output is removed on any failure.
func DecompressFileEx(requested *engine.Engine, strictMatch bool, compressedPath, outputPath string) error {
	if compressedPath == outputPath {
		return fmt.Errorf("compressed and output paths must be different")
	}

	in, err := os.Open(compressedPath)
	if err != nil {
		return fmt.Errorf("cannot open compressed file '%s': %w", compressedPath, err)
	}
	defer in.Close()

	br := bufio.NewReaderSize(in, ioBufferSize)
	hdr, err := header.Read(br)
	if err != nil {
		return err
	}

	// Resolve the decoder engine against the detected container format.
	var eng *engine.Engine
	if requested != nil && requested.FormatVersion == hdr.FormatVersion {
		eng = requested
	} else if strictMatch && requested != nil {
		fmt.Fprintf(Stderr,
			"Error: Archive '%s' uses format %s, but engine '%s' supports %s.\n"+
				"       Omit -e for auto-detection or pick a %s-compatible engine.\n",
			compressedPath,
			header.FormatName(hdr.FormatVersion),
			requested.Name,
			header.FormatName(requested.FormatVersion),
			header.FormatName(hdr.FormatVersion))
		engine.PrintEngines(Stderr, requested)
		return fmt.Errorf("archive format %s does not match engine '%s' (%s)", header.FormatName(hdr.FormatVersion), requested.Name, header.FormatName(requested.FormatVersion))
	} else {
		eng = engine.BestEngineForFormat(hdr.FormatVersion)
		if eng == nil {
			fmt.Fprintf(Stderr, "Error: No registered engine supports archive format %s.\n", header.FormatName(hdr.FormatVersion))
			return fmt.Errorf("no registered engine supports archive format %s", header.FormatName(hdr.FormatVersion))
		}
		if requested != nil && eng != requested {
			fmt.Fprintf(Stdout, "  Note            : Archive is %s; auto-selected compatible engine '%s'.\n",
				header.FormatName(hdr.FormatVersion), eng.Name)
		}
	}

	// Only HUF1 requires rebuilding the heap Huffman tree before decoding.
	var root *huffman.Node
	if hdr.FormatVersion == header.FmtHUF1 {
		root = huffman.Build(&hdr.Freq)
	}

	out, err := os.Create(outputPath)
	if err != nil {
		return fmt.Errorf("cannot create output file '%s': %w", outputPath, err)
	}
	ok := false
	defer func() {
		out.Close()
		if !ok {
			removePartial(outputPath)
		}
	}()

	bw := bufio.NewWriterSize(out, ioBufferSize)
	if err := eng.DecodeStream(br, bw, root, hdr, compressedPath, outputPath); err != nil {
		return err
	}
	if err := bw.Flush(); err != nil {
		return fmt.Errorf("failed to flush decoded output to '%s': %w", outputPath, err)
	}
	if err := out.Close(); err != nil {
		return fmt.Errorf("failed to finalize restored file '%s': %w", outputPath, err)
	}
	ok = true

	// Independently hash the restored file from disk and compare against
	// the header digest (constant-time), exactly as the C version does.
	restoredHash, err := digest.FileSHA256(outputPath)
	if err != nil {
		ok = false
		return err
	}
	hashMatch := subtle.ConstantTimeCompare(hdr.SHA256[:], restoredHash[:]) == 1

	fmt.Fprintln(Stdout, "Decompression complete!")
	fmt.Fprintf(Stdout, "  Engine / Format : %s [%s] (%s)\n", eng.Name, header.FormatName(hdr.FormatVersion), eng.Description)
	fmt.Fprintf(Stdout, "  Restored file   : %s (%d bytes)\n", outputPath, hdr.OriginalSize)
	fmt.Fprintf(Stdout, "  Expected SHA-256: %s\n", digest.Hex(hdr.SHA256))
	fmt.Fprintf(Stdout, "  Restored SHA-256: %s\n", digest.Hex(restoredHash))

	if !hashMatch {
		ok = false
		return fmt.Errorf("integrity check failed (SHA-256 mismatch — file may be corrupted!)")
	}
	fmt.Fprintln(Stdout, "  Integrity Check : PASSED (SHA-256 hashes match byte-for-byte)")
	return nil
}

// VerifyDecompressedFile independently verifies a restored file against
// an archive's stored SHA-256 digest without decompressing (HUF1 or
// HUF2): it reads only the archive header, hashes the restored file,
// and compares digests in constant time. Mismatch is reported as
// VERIFICATION FAILED and returned as an error.
func VerifyDecompressedFile(compressedPath, restoredPath string) error {
	in, err := os.Open(compressedPath)
	if err != nil {
		return fmt.Errorf("cannot open compressed archive '%s': %w", compressedPath, err)
	}
	br := bufio.NewReaderSize(in, ioBufferSize)
	hdr, err := header.Read(br)
	in.Close()
	if err != nil {
		return err
	}

	actualHash, err := digest.FileSHA256(restoredPath)
	if err != nil {
		return err
	}

	match := subtle.ConstantTimeCompare(hdr.SHA256[:], actualHash[:]) == 1

	fmt.Fprintln(Stdout, "Integrity Verification:")
	fmt.Fprintf(Stdout, "  Archive file    : %s [%s]\n", compressedPath, header.FormatName(hdr.FormatVersion))
	fmt.Fprintf(Stdout, "  Restored file   : %s\n", restoredPath)
	fmt.Fprintf(Stdout, "  Expected SHA-256: %s\n", digest.Hex(hdr.SHA256))
	fmt.Fprintf(Stdout, "  Actual SHA-256  : %s\n", digest.Hex(actualHash))

	if !match {
		return fmt.Errorf("verification failed (SHA-256 mismatch)")
	}
	fmt.Fprintln(Stdout, "  Result          : VERIFICATION SUCCEEDED")
	return nil
}

// removePartial deletes a partially written output file after a failed
// compress/decompress, so failures never leave corrupt artifacts behind.
// Removal errors are ignored: the original failure is already reported.
func removePartial(path string) {
	_ = os.Remove(path)
}
