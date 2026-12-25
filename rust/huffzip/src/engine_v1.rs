//! Baseline engine v1 (`engine_v1.c` in C): bit-by-bit codec with
//! pointer-based tree walk.
//!
//! This is the original implementation, unchanged in behavior: per-bit
//! writes via [`crate::bitstream::BitWriter`] and heap-pointer tree
//! traversal on decode. Kept as the correctness reference; emits
//! byte-identical HUF1 archives to v2. Plugged out with
//! `--no-default-features --features v2,v3` (C: `-DENABLE_ENGINE_V1=0`).

use std::io::{Read, Write};
use std::path::Path;

use crate::bitstream::{BitReader, BitWriter};
use crate::engine::HuffEngine;
use crate::error::{Result, huff_err};
use crate::header::HuffHeader;
use crate::huffman::{HuffmanNode, generate_codes};
use crate::sha256::analyze_input;
use crate::{HUFF_FMT_HUF1, IO_BUFFER_SIZE, MAX_SYMBOLS, SHA256_LEN};

/// v1 Pass 1: single-table histogram + size + SHA-256 (baseline).
fn v1_analyze(reader: &mut dyn Read) -> Result<([u64; MAX_SYMBOLS], u64, [u8; SHA256_LEN])> {
    analyze_input(reader)
}

/// v1 Pass 2: per-bit encode loop over the full code table.
#[allow(clippy::too_many_arguments)]
fn v1_encode_stream(
    input: &mut dyn Read,
    output: &mut dyn Write,
    root: Option<&HuffmanNode>,
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let codes = generate_codes(root);
    let mut bw = BitWriter::new(output);
    let mut in_buf = vec![0u8; IO_BUFFER_SIZE];
    let mut encoded_bytes: u64 = 0;
    loop {
        let n = input
            .read(&mut in_buf)
            .map_err(|e| huff_err!("Read error during Pass 2 on '{}': {}", in_path.display(), e))?;
        if n == 0 {
            break;
        }
        for &byte in &in_buf[..n] {
            bw.write_code(&codes[byte as usize].bits).map_err(|e| {
                huff_err!(
                    "Write failure while encoding '{}': {}",
                    out_path.display(),
                    e
                )
            })?;
        }
        encoded_bytes += n as u64;
    }
    if encoded_bytes != hdr.original_size {
        return Err(huff_err!("Input file size changed during compression."));
    }
    let actual_padding = bw
        .flush()
        .map_err(|e| huff_err!("Failed to flush final bitstream bytes: {e}"))?;
    if actual_padding != hdr.padding_bits {
        return Err(huff_err!("Internal padding calculation mismatch (v1)."));
    }
    Ok(())
}

/// v1 decode: per-bit reads + heap-pointer tree walk (lone-leaf streams
/// consume one `0` bit per byte, exactly as in C).
#[allow(clippy::too_many_arguments)]
fn v1_decode_stream(
    input: &mut dyn Read,
    output: &mut dyn Write,
    root: Option<&HuffmanNode>,
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let mut br = BitReader::new(input);
    if hdr.original_size == 0 {
        // Empty archive: no payload; audit clean EOF and return (C skips
        // the decode loop entirely when original_size == 0).
        let _ = br.verify_clean_eof(hdr.padding_bits)?;
        return Ok(());
    }
    let root = root.ok_or_else(|| huff_err!("Internal error: HUF1 decode without a tree."))?;
    let mut out_buf: Vec<u8> = Vec::with_capacity(IO_BUFFER_SIZE);

    if hdr.original_size > 0 {
        if root.is_leaf {
            for _ in 0..hdr.original_size {
                match br.read_bit()? {
                    Some(0) => {}
                    Some(_) => {
                        return Err(huff_err!("Corrupted bitstream in single-symbol payload."));
                    }
                    None => {
                        if br.io_error() {
                            return Err(huff_err!(
                                "Read error while decompressing '{}'.",
                                in_path.display()
                            ));
                        }
                        return Err(huff_err!(
                            "Unexpected EOF while decoding single-symbol stream."
                        ));
                    }
                }
                out_buf.push(root.symbol);
                if out_buf.len() == IO_BUFFER_SIZE {
                    output.write_all(&out_buf).map_err(|e| {
                        huff_err!("Write failure on '{}': {}", out_path.display(), e)
                    })?;
                    out_buf.clear();
                }
            }
        } else {
            for i in 0..hdr.original_size {
                let mut curr: &HuffmanNode = root;
                while !curr.is_leaf {
                    let bit = match br.read_bit()? {
                        Some(b) => b,
                        None => {
                            if br.io_error() {
                                return Err(huff_err!(
                                    "Read error while decompressing '{}'.",
                                    in_path.display()
                                ));
                            }
                            return Err(huff_err!(
                                "Unexpected EOF at byte {} of {}.",
                                i,
                                hdr.original_size
                            ));
                        }
                    };
                    curr = if bit == 0 {
                        curr.left.as_deref()
                    } else {
                        curr.right.as_deref()
                    }
                    .ok_or_else(|| huff_err!("Corrupted Huffman traversal state."))?;
                }
                out_buf.push(curr.symbol);
                if out_buf.len() == IO_BUFFER_SIZE {
                    output.write_all(&out_buf).map_err(|e| {
                        huff_err!("Write failure on '{}': {}", out_path.display(), e)
                    })?;
                    out_buf.clear();
                }
            }
        }
        if !out_buf.is_empty() {
            output.write_all(&out_buf).map_err(|e| {
                huff_err!(
                    "Failed to flush decoded output to '{}': {}",
                    out_path.display(),
                    e
                )
            })?;
        }
    }

    let _ = br.verify_clean_eof(hdr.padding_bits)?;
    Ok(())
}

/// Baseline engine instance (bit-by-bit, pointer walk) — writes HUF1.
pub static ENGINE_V1: HuffEngine = HuffEngine {
    name: "v1",
    description: "Baseline bit-by-bit codec with pointer-based tree decoder",
    format_version: HUFF_FMT_HUF1,
    analyze: v1_analyze,
    encode_stream: v1_encode_stream,
    decode_stream: v1_decode_stream,
};
