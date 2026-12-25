//! Core driver: compress, decompress & verify (`compress.c` in C).
//!
//! Owns the shared container pipeline for HUF1 + HUF2: header
//! preparation/write/validation (see [`crate::header`]), deterministic
//! tree build (HUF1 only), padding pre-computation, partial-output
//! cleanup, and SHA-256 verification. Hot paths are delegated to the
//! selected [`crate::engine::HuffEngine`]. Decompression auto-detects
//! the container format from the header magic and picks the newest
//! compatible engine; an explicitly selected engine whose format
//! mismatches the archive fails cleanly (with guidance) in strict mode.
//!
//! Each public verb prints the C-mirroring summary to stdout on success
//! (and `Error: ...` diagnostics to stderr on failure) and returns
//! `Ok(())` / `Err(HuffError)`. The binary maps that to exit code 0/1.

use std::fs::File;
use std::io::{BufReader, BufWriter, Write};
use std::path::Path;

use crate::IO_BUFFER_SIZE;
use crate::engine::{
    HuffEngine, best_engine_for_format, default_engine, format_name, print_engines,
};
use crate::error::{HuffError, Result, huff_err};
use crate::header::{
    HuffHeader, huff_header_byte_size, huff_prepare_header, read_header, write_header,
};
use crate::huffman::build_huffman_tree;
use crate::sha256::{compute_file_sha256, digests_equal, sha256_hex};

/// Prints one `Error: ...` diagnostic line to stderr (the C convention).
fn print_error(msg: &str) {
    eprintln!("Error: {msg}");
}

/// Compresses `input_path` into a self-contained `output_path` archive
/// using the default engine (v3 when registered, else the newest
/// remaining — see [`crate::engine::default_engine`]).
///
/// Pass 1 (`analyze`) counts frequencies and hashes the input; the
/// header (including a pre-computed `padding_bits`) is written before
/// Pass 2 streams the payload. On any failure the partial output file
/// is removed. Rejects identical input/output paths.
pub fn compress_file(input_path: &Path, output_path: &Path) -> Result<()> {
    let Some(engine) = default_engine() else {
        let msg = "No compression engines registered (enable at least one).".to_string();
        print_error(&msg);
        return Err(huff_err!("{msg}"));
    };
    compress_file_with_engine(engine, input_path, output_path)
}

/// Compresses with an explicit engine (shared container driver, mirroring
/// `compress_file_with_engine` in C).
pub fn compress_file_with_engine(
    engine: &HuffEngine,
    input_path: &Path,
    output_path: &Path,
) -> Result<()> {
    match compress_inner(engine, input_path, output_path) {
        Ok(()) => Ok(()),
        Err(e) => {
            // Remove the partial archive — but only if this call created
            // it. The same-path rejection happens before any creation, and
            // deleting there would destroy the input file (the C version
            // returns before its `remove()` cleanup in that case).
            if input_path != output_path {
                let _ = std::fs::remove_file(output_path);
            }
            match e {
                HuffError::HashMismatch => {
                    print_error("SHA-256 mismatch");
                    Err(HuffError::HashMismatch)
                }
                other => {
                    print_error(&other.to_string());
                    Err(other)
                }
            }
        }
    }
}

/// Compression body; on error the caller (`compress_file_with_engine`)
/// removes the partial archive. The summary is printed only on success.
fn compress_inner(engine: &HuffEngine, input_path: &Path, output_path: &Path) -> Result<()> {
    if input_path == output_path {
        return Err(huff_err!("Input and output paths must be different."));
    }

    let mut in_file = File::open(input_path)
        .map_err(|e| huff_err!("Cannot open input file '{}': {}", input_path.display(), e))?;

    // Pass 1 delegated to the active engine.
    let (freq, original_size, digest) = (engine.analyze)(&mut in_file)?;
    let symbol_count = freq.iter().filter(|&&f| f > 0).count() as u16;

    let mut hdr = HuffHeader::for_format(engine.format_version);
    hdr.freq = freq;
    hdr.original_size = original_size;
    hdr.sha256 = digest;
    hdr.symbol_count = symbol_count;

    let root = build_huffman_tree(&freq);
    let payload_bytes = huff_prepare_header(&mut hdr, root.as_deref())?;

    // Rewind input file for Pass 2 (compression requires a seekable file).
    use std::io::Seek;
    in_file.seek(std::io::SeekFrom::Start(0)).map_err(|e| {
        huff_err!(
            "Cannot rewind input file '{}' (must be a seekable file): {}",
            input_path.display(),
            e
        )
    })?;

    let out_file = File::create(output_path)
        .map_err(|e| huff_err!("Cannot open output file '{}': {}", output_path.display(), e))?;
    let mut out = BufWriter::with_capacity(IO_BUFFER_SIZE, out_file);

    write_header(&mut out, &hdr)?;

    // Pass 2 delegated to the active engine.
    if hdr.original_size > 0 {
        (engine.encode_stream)(
            &mut in_file,
            &mut out,
            root.as_deref(),
            &hdr,
            input_path,
            output_path,
        )?;
    }

    out.flush().map_err(|e| {
        huff_err!(
            "Failed to finalize output file '{}': {}",
            output_path.display(),
            e
        )
    })?;
    drop(out);

    // Summary (mirrors the C printf block byte-for-byte).
    let header_bytes = huff_header_byte_size(&hdr);
    let compressed_total = header_bytes + payload_bytes;
    println!("Compression complete!");
    println!(
        "  Engine / Format : {} [{}] ({})",
        engine.name,
        format_name(hdr.format_version),
        engine.description
    );
    println!(
        "  Input file      : {} ({} bytes)",
        input_path.display(),
        original_size
    );
    println!(
        "  Output file     : {} ({} bytes [header: {}, payload: {}])",
        output_path.display(),
        compressed_total,
        header_bytes,
        payload_bytes
    );
    if original_size > 0 {
        let ratio = 100.0 * (compressed_total as f64 / original_size as f64);
        println!("  Size ratio      : {ratio:.2}% of original");
    } else {
        println!("  Note            : Empty input file compressed (metadata-only archive).");
    }
    println!("  Original SHA-256: {}", sha256_hex(&digest));
    Ok(())
}

/// Decompresses with an explicit engine (strict format match, mirroring
/// `decompress_file_with_engine` in C): an archive whose format the
/// engine does not speak is rejected cleanly before any output is made.
pub fn decompress_file_with_engine(
    engine: &HuffEngine,
    compressed_path: &Path,
    output_path: &Path,
) -> Result<()> {
    decompress_file_ex(Some(engine), true, compressed_path, output_path)
}

/// Decompresses an archive (auto engine selection, mirroring
/// `decompress_file` in C): the container format is detected from the
/// header magic and the newest registered compatible engine decodes it.
pub fn decompress_file(compressed_path: &Path, output_path: &Path) -> Result<()> {
    decompress_file_ex(None, false, compressed_path, output_path)
}

/// Decompresses with explicit/auto engine resolution by format,
/// mirroring `decompress_file_ex` in C.
///
/// - `requested` speaking the archive's format: used as-is.
/// - `requested` mismatching + `strict_match`: clean failure with
///   guidance (and the engine listing on stderr), no partial output.
/// - otherwise (or `requested == None`): the newest registered engine
///   for the detected format is auto-selected; none registered fails
///   cleanly.
///
/// HUF1 rebuilds its tree; HUF2 decodes treelessly (`root == None`).
/// Clean-EOF is verified inside the engine, then the restored file is
/// independently hashed and compared. Partial output is removed on
/// failure — except a SHA-256 mismatch, where (as in C) the restored
/// file is kept for inspection.
pub fn decompress_file_ex(
    requested: Option<&HuffEngine>,
    strict_match: bool,
    compressed_path: &Path,
    output_path: &Path,
) -> Result<()> {
    if compressed_path == output_path {
        let msg = "Compressed and output paths must be different.".to_string();
        print_error(&msg);
        return Err(huff_err!("{msg}"));
    }

    match decompress_inner(requested, strict_match, compressed_path, output_path) {
        Ok(()) => Ok(()),
        Err(HuffError::HashMismatch) => Err(HuffError::HashMismatch),
        Err(e) => {
            // Remove partial output only when this call created it; the
            // same-path guard above returns before creation, and deleting
            // there would destroy the archive input (as in C). Strict
            // format mismatches fail before creation, so the remove is a
            // no-op there — and never removes a pre-existing file only
            // if the paths differ (creation already truncated it).
            let _ = std::fs::remove_file(output_path);
            print_error(&e.to_string());
            Err(e)
        }
    }
}

/// Decompression body. Decode/IO errors propagate (the wrapper removes
/// the partial file); a hash mismatch is reported here with the
/// C-mirroring summary and returned as [`HuffError::HashMismatch`]
/// *without* removing the restored file.
fn decompress_inner(
    requested: Option<&HuffEngine>,
    strict_match: bool,
    compressed_path: &Path,
    output_path: &Path,
) -> Result<()> {
    let in_file = File::open(compressed_path).map_err(|e| {
        huff_err!(
            "Cannot open compressed file '{}': {}",
            compressed_path.display(),
            e
        )
    })?;
    let mut in_buf = BufReader::with_capacity(IO_BUFFER_SIZE, in_file);
    let hdr = read_header(&mut in_buf)?;

    // Resolve decoder engine against the detected container format.
    let engine: &HuffEngine = match requested {
        Some(req) if req.format_version == hdr.format_version => req,
        Some(req) if strict_match => {
            eprintln!(
                "Error: Archive '{}' uses format {}, but engine '{}' supports {}.",
                compressed_path.display(),
                format_name(hdr.format_version),
                req.name,
                format_name(req.format_version)
            );
            eprintln!(
                "       Omit -e for auto-detection or pick a {}-compatible engine.",
                format_name(hdr.format_version)
            );
            eprint!("{}", print_engines(Some(req)));
            return Err(huff_err!(
                "Archive '{}' uses format {}, but engine '{}' supports {}.",
                compressed_path.display(),
                format_name(hdr.format_version),
                req.name,
                format_name(req.format_version)
            ));
        }
        _ => {
            let Some(best) = best_engine_for_format(hdr.format_version) else {
                return Err(huff_err!(
                    "No registered engine supports archive format {}.",
                    format_name(hdr.format_version)
                ));
            };
            if let Some(req) = requested
                && best.name != req.name
            {
                println!(
                    "  Note            : Archive is {}; auto-selected compatible engine '{}'.",
                    format_name(hdr.format_version),
                    best.name
                );
            }
            best
        }
    };

    // Only HUF1 requires rebuilding the heap Huffman tree before decoding.
    let root = if hdr.format_version == crate::HUFF_FMT_HUF1 {
        build_huffman_tree(&hdr.freq)
    } else {
        None
    };

    let out_file = File::create(output_path).map_err(|e| {
        huff_err!(
            "Cannot create output file '{}': {}",
            output_path.display(),
            e
        )
    })?;
    let mut out = BufWriter::with_capacity(IO_BUFFER_SIZE, out_file);

    (engine.decode_stream)(
        &mut in_buf,
        &mut out,
        root.as_deref(),
        &hdr,
        compressed_path,
        output_path,
    )?;

    out.flush().map_err(|e| {
        huff_err!(
            "Failed to finalize restored file '{}': {}",
            output_path.display(),
            e
        )
    })?;
    drop(out);
    drop(in_buf);

    // Independently hash the restored file from disk and compare.
    let restored_hash = compute_file_sha256(output_path)?;
    let hash_match = digests_equal(&hdr.sha256, &restored_hash);

    println!("Decompression complete!");
    println!(
        "  Engine / Format : {} [{}] ({})",
        engine.name,
        format_name(hdr.format_version),
        engine.description
    );
    println!(
        "  Restored file   : {} ({} bytes)",
        output_path.display(),
        hdr.original_size
    );
    println!("  Expected SHA-256: {}", sha256_hex(&hdr.sha256));
    println!("  Restored SHA-256: {}", sha256_hex(&restored_hash));
    if hash_match {
        println!("  Integrity Check : PASSED (SHA-256 hashes match byte-for-byte)");
        Ok(())
    } else {
        eprintln!("  Integrity Check : FAILED (SHA-256 mismatch — file may be corrupted!)");
        Err(HuffError::HashMismatch)
    }
}

/// Independently verifies a restored file against an archive's stored
/// SHA-256 digest without decompressing (HUF1 or HUF2). Mirrors
/// `verify_decompressed_file` in C.
pub fn verify_decompressed_file(compressed_path: &Path, restored_path: &Path) -> Result<()> {
    match verify_inner(compressed_path, restored_path) {
        Ok(()) => Ok(()),
        Err(HuffError::HashMismatch) => Err(HuffError::HashMismatch),
        Err(e) => {
            print_error(&e.to_string());
            Err(e)
        }
    }
}

/// Verification body; prints the C-mirroring summary on both outcomes.
/// A mismatch prints the FAILED line to stderr (as in C) and returns
/// [`HuffError::HashMismatch`]; other errors propagate to the wrapper,
/// which prints the single `Error: ...` line.
fn verify_inner(compressed_path: &Path, restored_path: &Path) -> Result<()> {
    let in_file = File::open(compressed_path).map_err(|e| {
        huff_err!(
            "Cannot open compressed archive '{}': {}",
            compressed_path.display(),
            e
        )
    })?;
    let mut in_buf = BufReader::with_capacity(IO_BUFFER_SIZE, in_file);
    let hdr = read_header(&mut in_buf)?;
    drop(in_buf);

    let actual_hash = compute_file_sha256(restored_path)?;
    let matched = digests_equal(&hdr.sha256, &actual_hash);

    println!("Integrity Verification:");
    println!(
        "  Archive file    : {} [{}]",
        compressed_path.display(),
        format_name(hdr.format_version)
    );
    println!("  Restored file   : {}", restored_path.display());
    println!("  Expected SHA-256: {}", sha256_hex(&hdr.sha256));
    println!("  Actual SHA-256  : {}", sha256_hex(&actual_hash));
    if matched {
        println!("  Result          : VERIFICATION SUCCEEDED");
        Ok(())
    } else {
        eprintln!("  Result          : VERIFICATION FAILED (SHA-256 mismatch)");
        Err(HuffError::HashMismatch)
    }
}
