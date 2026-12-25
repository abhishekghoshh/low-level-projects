//! Optimized engine v2 (`engine_v2.c` in C): packed codes, 64-bit
//! accumulator, 12-bit flat LUT decoder.
//!
//! Hot-path refactors over v1 with byte-identical HUF1 output:
//!
//! - **Pass 1:** 4-way interleaved histograms
//!   ([`crate::sha256::analyze_input_v2`]).
//! - **Encode:** L1-resident [`FastCode`] table + 64-bit MSB-aligned
//!   accumulator emitting 8-byte BE words; a lazy full-code fallback
//!   only for >64-bit codes; a single-symbol bulk-zero fast path.
//! - **Decode:** 64-bit [`crate::bitstream::BitReader64`] with bulk
//!   refill + a 12-bit flat LUT (one lookup for codes ≤12 bits) +
//!   a contiguous [`FlatNode`] fallback for longer codes; single-symbol
//!   bulk check.
//!
//! The shared fast helpers ([`encode_single_symbol_fast`],
//! [`encode_with_fast_codes`], [`decode_single_symbol_fast`]) are also
//! used by engine v3, so this module compiles whenever `v2` **or** `v3`
//! is enabled — mirroring C's `ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3`
//! guard. The v2 engine instance itself is registered only under `v2`.

use std::io::{Read, Write};
use std::path::Path;

#[cfg(feature = "v2")]
use crate::HUFF_FMT_HUF1;
#[cfg(feature = "v2")]
use crate::SHA256_LEN;
use crate::bitstream::{BitReader64, BitWriter64};
#[cfg(feature = "v2")]
use crate::engine::HuffEngine;
use crate::error::{Result, huff_err};
use crate::header::HuffHeader;
use crate::huffman::HuffmanNode;
#[cfg(feature = "v2")]
use crate::huffman::generate_codes;
#[cfg(feature = "v2")]
use crate::sha256::analyze_input_v2;
use crate::{IO_BUFFER_SIZE, MAX_SYMBOLS, MAX_TREE_NODES};

/// LUT width in bits (12): codes at most this long decode in one lookup.
pub const V2_LUT_BITS: usize = 12;
/// Number of LUT entries: 4096 × 2 bytes = 8 KiB.
pub const V2_LUT_SIZE: usize = 1 << V2_LUT_BITS;

/// L1-resident packed code (16 bytes × 256 = 4 KiB table), mirroring the
/// C `FastCode` struct.
///
/// `bits` is LSB-aligned (code value in the low `length` bits); `length`
/// 1..=64 is the fast path, 0 marks rare codes longer than 64 bits
/// (handled via the full [`crate::huffman::HuffmanCode`] table).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct FastCode {
    /// Packed code value (low `length` bits).
    pub bits: u64,
    /// Code length in bits (0 = absent, or >64 handled by slow table).
    pub length: u8,
}

/// Cache-friendly flat tree node (int16 indices, no pointer chasing),
/// mirroring the C `FlatNode` struct. Index 0 is the root.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct FlatNode {
    /// Left (0-branch) child flat index, or -1 for a leaf.
    pub left: i16,
    /// Right (1-branch) child flat index, or -1 for a leaf.
    pub right: i16,
    /// Byte value for leaves; 0 for internal nodes.
    pub symbol: u8,
    /// Whether this node is a symbol leaf.
    pub is_leaf: bool,
}

/// 2-byte LUT slot: `len > 0` decodes directly; `len == 0` falls back to
/// the flat tree (or the canonical slow path in v3).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct LutEntry {
    /// Decoded byte when `len > 0`.
    pub symbol: u8,
    /// Code length in bits (0 = fallback slot).
    pub len: u8,
}

/// Builds packed fast codes for every symbol via DFS (left=0, right=1),
/// mirroring `build_fast_codes` in C. Returns the maximum code length
/// in the tree (0 for an empty tree; lone symbol: length 1, bits 0).
pub fn build_fast_codes(root: Option<&HuffmanNode>) -> ([FastCode; MAX_SYMBOLS], u16) {
    let mut out = [FastCode::default(); MAX_SYMBOLS];
    let Some(root) = root else { return (out, 0) };
    if root.is_leaf {
        out[root.symbol as usize] = FastCode { bits: 0, length: 1 };
        return (out, 1);
    }
    let mut max_len: u16 = 0;
    build_fast_codes_rec(root, &mut out, 0, 0, &mut max_len);
    (out, max_len)
}

/// DFS packing step: `cur_bits` is the LSB-aligned prefix so far; codes
/// deeper than 64 bits are marked length 0 (slow-table fallback).
fn build_fast_codes_rec(
    node: &HuffmanNode,
    out: &mut [FastCode; MAX_SYMBOLS],
    cur_bits: u64,
    depth: u16,
    max_len: &mut u16,
) {
    if node.is_leaf {
        if depth > *max_len {
            *max_len = depth;
        }
        out[node.symbol as usize] = if depth <= 64 {
            FastCode {
                bits: cur_bits,
                length: depth as u8,
            }
        } else {
            FastCode::default() // length 0 -> Handled via slow_codes
        };
        return;
    }
    let next_left = if depth < 64 { cur_bits << 1 } else { 0 };
    let next_right = if depth < 64 { (cur_bits << 1) | 1 } else { 0 };
    if let Some(left) = &node.left {
        build_fast_codes_rec(left, out, next_left, depth + 1, max_len);
    }
    if let Some(right) = &node.right {
        build_fast_codes_rec(right, out, next_right, depth + 1, max_len);
    }
}

/// Flattens a Huffman tree into a contiguous [`FlatNode`] array (index 0
/// = root), mirroring `build_flat_tree` in C. A `None` root yields a
/// zeroed array.
pub fn build_flat_tree(root: Option<&HuffmanNode>) -> [FlatNode; MAX_TREE_NODES] {
    let mut out = [FlatNode::default(); MAX_TREE_NODES];
    if let Some(root) = root {
        let mut next_idx: u16 = 0;
        build_flat_tree_rec(root, &mut out, &mut next_idx);
    }
    out
}

/// Recursive flattening step for [`build_flat_tree`]; returns the flat
/// index assigned to `node`.
fn build_flat_tree_rec(
    node: &HuffmanNode,
    out: &mut [FlatNode; MAX_TREE_NODES],
    next_idx: &mut u16,
) -> i16 {
    let idx = *next_idx as i16;
    *next_idx += 1;
    if node.is_leaf {
        out[idx as usize] = FlatNode {
            left: -1,
            right: -1,
            symbol: node.symbol,
            is_leaf: true,
        };
        return idx;
    }
    out[idx as usize].symbol = 0;
    out[idx as usize].is_leaf = false;
    if let Some(left) = &node.left {
        let l = build_flat_tree_rec(left, out, next_idx);
        out[idx as usize].left = l;
    }
    if let Some(right) = &node.right {
        let r = build_flat_tree_rec(right, out, next_idx);
        out[idx as usize].right = r;
    }
    idx
}

/// Fills the 12-bit lookup table from a tree, mirroring `fill_lut` in C.
/// Leaves at depth ≤12 replicate their entry over every suffix; deeper
/// subtrees keep `len == 0` slots (flat fallback).
pub fn fill_lut(root: Option<&HuffmanNode>) -> [LutEntry; V2_LUT_SIZE] {
    let mut lut = [LutEntry::default(); V2_LUT_SIZE];
    let Some(root) = root else { return lut };
    if root.is_leaf {
        // Lone symbol: code is the single bit 0; every LUT slot whose top
        // bit is 0 decodes (len 1). Slots with top bit 1 stay len=0 and
        // are rejected by the flat walk exactly as v1 rejects a 1 bit.
        for (i, e) in lut.iter_mut().enumerate() {
            if (i >> (V2_LUT_BITS - 1)) == 0 {
                e.symbol = root.symbol;
                e.len = 1;
            }
        }
        return lut;
    }
    fill_lut_rec(root, &mut lut, 0, 0);
    lut
}

/// DFS filling LUT ranges for leaves at depth ≤ [`V2_LUT_BITS`].
fn fill_lut_rec(node: &HuffmanNode, lut: &mut [LutEntry; V2_LUT_SIZE], prefix: u32, depth: u8) {
    if node.is_leaf {
        let shift = (V2_LUT_BITS - depth as usize) as u32;
        let base = prefix << shift;
        let count = 1u32 << shift;
        let e = LutEntry {
            symbol: node.symbol,
            len: depth,
        };
        for i in 0..count {
            lut[(base + i) as usize] = e;
        }
        return;
    }
    if depth as usize == V2_LUT_BITS {
        return; // Leave slots len=0 so the decoder falls back to the flat tree.
    }
    if let Some(left) = &node.left {
        fill_lut_rec(left, lut, prefix << 1, depth + 1);
    }
    if let Some(right) = &node.right {
        fill_lut_rec(right, lut, (prefix << 1) | 1, depth + 1);
    }
}

/* ------------------------------------------------------------------ */
/* Shared v2/v3 encode/decode helpers (fast_internal.h in C)           */
/* ------------------------------------------------------------------ */

/// Encodes a single-symbol stream as bulk zero bits (v2/v3 shared):
/// reads the whole input (verifying its size against the header), then
/// writes `ceil(original_size / 8)` zero bytes. Mirrors
/// `encode_single_symbol_fast` in C.
pub fn encode_single_symbol_fast<R: Read + ?Sized, W: Write + ?Sized>(
    input: &mut R,
    output: &mut W,
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let zero_buf = [0u8; IO_BUFFER_SIZE];
    let mut in_buf = vec![0u8; IO_BUFFER_SIZE];
    let mut encoded_bytes: u64 = 0;
    loop {
        let n = input
            .read(&mut in_buf)
            .map_err(|e| huff_err!("Read error during Pass 2 on '{}': {}", in_path.display(), e))?;
        if n == 0 {
            break;
        }
        encoded_bytes += n as u64;
    }
    if encoded_bytes != hdr.original_size {
        return Err(huff_err!("Input file size changed during compression."));
    }
    let mut total_out = hdr.original_size / 8
        + if !hdr.original_size.is_multiple_of(8) {
            1
        } else {
            0
        };
    while total_out > 0 {
        let chunk = (total_out as usize).min(IO_BUFFER_SIZE);
        output.write_all(&zero_buf[..chunk]).map_err(|e| {
            huff_err!(
                "Write failure while encoding '{}': {}",
                out_path.display(),
                e
            )
        })?;
        total_out -= chunk as u64;
    }
    Ok(())
}

/// Register-local 64-bit accumulator encode (all codes ≤64 bits), shared
/// by v2 (tree codes) and v3 (canonical codes). Mirrors
/// `encode_with_fast_codes` in C: the accumulator stays in locals for
/// the hot loop and is handed to the [`BitWriter64`] only for the final
/// flush, where the padding is cross-checked against the header.
pub fn encode_with_fast_codes<R: Read + ?Sized, W: Write + ?Sized>(
    input: &mut R,
    output: &mut W,
    fast_codes: &[FastCode; MAX_SYMBOLS],
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let mut accum: u64 = 0;
    let mut bit_count: u32 = 0;
    let mut stage = vec![0u8; IO_BUFFER_SIZE];
    let mut buf_pos: usize = 0;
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
            let fc = fast_codes[byte as usize];
            let len = fc.length as u32;
            let bits = fc.bits;
            if bit_count == 64 {
                if buf_pos + 8 > IO_BUFFER_SIZE {
                    output.write_all(&stage[..buf_pos]).map_err(|e| {
                        huff_err!(
                            "Write failure while encoding '{}': {}",
                            out_path.display(),
                            e
                        )
                    })?;
                    buf_pos = 0;
                }
                let mut word = [0u8; 8];
                crate::util::put_u64_be(&mut word, accum);
                stage[buf_pos..buf_pos + 8].copy_from_slice(&word);
                buf_pos += 8;
                accum = 0;
                bit_count = 0;
            }
            let room = 64 - bit_count;
            if len <= room {
                accum |= bits << (room - len);
                bit_count += len;
            } else {
                let rem = len - room;
                accum |= bits >> rem;
                if buf_pos + 8 > IO_BUFFER_SIZE {
                    output.write_all(&stage[..buf_pos]).map_err(|e| {
                        huff_err!(
                            "Write failure while encoding '{}': {}",
                            out_path.display(),
                            e
                        )
                    })?;
                    buf_pos = 0;
                }
                let mut word = [0u8; 8];
                crate::util::put_u64_be(&mut word, accum);
                stage[buf_pos..buf_pos + 8].copy_from_slice(&word);
                buf_pos += 8;
                accum = bits << (64 - rem);
                bit_count = rem;
            }
        }
        encoded_bytes += n as u64;
    }
    if encoded_bytes != hdr.original_size {
        return Err(huff_err!("Input file size changed during compression."));
    }

    // Hand the register-local state to a BitWriter64 for the final flush:
    // staged whole words go out directly, then the seeded accumulator
    // flushes the tail (the Rust analogue of C assigning bw->accum /
    // bw->bit_count / bw->buf_pos before bitwriter64_flush).
    if buf_pos > 0 {
        output.write_all(&stage[..buf_pos]).map_err(|e| {
            huff_err!(
                "Write failure while encoding '{}': {}",
                out_path.display(),
                e
            )
        })?;
    }
    let mut bw = BitWriter64::new(&mut *output);
    bw.seed(accum, bit_count);
    let actual_padding = bw
        .flush()
        .map_err(|e| huff_err!("Failed to flush final bitstream bytes: {e}"))?;
    if actual_padding != hdr.padding_bits {
        return Err(huff_err!("Internal padding calculation mismatch."));
    }
    Ok(())
}

/// Decodes a single-symbol stream as bulk zero-bit runs (v2/v3 shared):
/// every emitted byte consumes one `0` bit; a `1` bit is corruption.
/// Mirrors `decode_single_symbol_fast` in C.
pub fn decode_single_symbol_fast<R: Read + ?Sized, W: Write + ?Sized>(
    br: &mut BitReader64<&mut R>,
    output: &mut W,
    symbol: u8,
    total_bytes: u64,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let mut out_buf = vec![0u8; IO_BUFFER_SIZE];
    let mut out_pos: usize = 0;
    let mut remaining = total_bytes;

    while remaining > 0 {
        if br.bits_avail() == 0 {
            br.refill();
            if br.bits_avail() == 0 {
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
        let mut n = remaining.min(br.bits_avail() as u64);
        let space = (IO_BUFFER_SIZE - out_pos) as u64;
        if n > space {
            n = space;
        }
        if (br.peek() >> (64 - n as u32)) != 0 {
            return Err(huff_err!("Corrupted bitstream in single-symbol payload."));
        }
        br.consume(n as u32);
        for slot in out_buf[out_pos..out_pos + n as usize].iter_mut() {
            *slot = symbol;
        }
        out_pos += n as usize;
        remaining -= n;
        if out_pos == IO_BUFFER_SIZE {
            output
                .write_all(&out_buf)
                .map_err(|e| huff_err!("Write failure on '{}': {}", out_path.display(), e))?;
            out_pos = 0;
        }
    }
    if out_pos > 0 {
        output.write_all(&out_buf[..out_pos]).map_err(|e| {
            huff_err!(
                "Failed to flush decoded output to '{}': {}",
                out_path.display(),
                e
            )
        })?;
    }
    Ok(())
}

/* ------------------------------------------------------------------ */
/* v2 engine callbacks (HUF1 only) -- compiled only under feature `v2`;      */
/* the shared helpers above always compile (v3 needs them).                  */

/// v2 Pass 1: delegate to the interleaved-histogram analyzer.
#[cfg(feature = "v2")]
fn v2_analyze(reader: &mut dyn Read) -> Result<([u64; MAX_SYMBOLS], u64, [u8; SHA256_LEN])> {
    analyze_input_v2(reader)
}

/// v2 Pass 2: 64-bit accumulator encode (packed fast path). Three
/// shapes: single-symbol bulk zeros; all-codes-≤64 register-local hot
/// loop; rare >64-bit trees mixing packed codes with the full per-bit
/// fallback table. Output bytes are identical to v1.
#[allow(clippy::too_many_arguments)]
#[cfg(feature = "v2")]
fn v2_encode_stream(
    input: &mut dyn Read,
    output: &mut dyn Write,
    root: Option<&HuffmanNode>,
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let root = root.ok_or_else(|| huff_err!("Internal error: HUF1 encode without a tree."))?;
    let (fast_codes, max_len) = build_fast_codes(Some(root));

    if root.is_leaf {
        return encode_single_symbol_fast(input, output, hdr, in_path, out_path);
    }
    if max_len <= 64 {
        return encode_with_fast_codes(input, output, &fast_codes, hdr, in_path, out_path);
    }

    // Rare pathological tree (> 64-bit codes): mix packed fast & full codes.
    let slow_codes = generate_codes(Some(root));
    let mut bw = BitWriter64::new(&mut *output);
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
            let fc = fast_codes[byte as usize];
            if fc.length != 0 {
                bw.write_bits(fc.bits, fc.length as u32).map_err(|e| {
                    huff_err!(
                        "Write failure while encoding '{}': {}",
                        out_path.display(),
                        e
                    )
                })?;
            } else {
                for &bit in &slow_codes[byte as usize].bits {
                    bw.write_bits(bit as u64, 1).map_err(|e| {
                        huff_err!(
                            "Write failure while encoding '{}': {}",
                            out_path.display(),
                            e
                        )
                    })?;
                }
            }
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
        return Err(huff_err!("Internal padding calculation mismatch (v2)."));
    }
    Ok(())
}

/// v2 decode: 12-bit LUT fast path + flat-array fallback walk.
#[allow(clippy::too_many_arguments)]
#[cfg(feature = "v2")]
fn v2_decode_stream(
    input: &mut dyn Read,
    output: &mut dyn Write,
    root: Option<&HuffmanNode>,
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let mut br = BitReader64::new(&mut *input);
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
            decode_single_symbol_fast(
                &mut br,
                output,
                root.symbol,
                hdr.original_size,
                in_path,
                out_path,
            )?;
        } else {
            // Build 12-bit flat LUT (8 KiB) and contiguous fallback tree.
            let lut = fill_lut(Some(root));
            let flat = build_flat_tree(Some(root));

            for i in 0..hdr.original_size {
                if br.bits_avail() < V2_LUT_BITS as u32 && !br.is_eof() {
                    br.refill();
                }
                if br.bits_avail() == 0 {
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

                let idx = (br.peek() >> (64 - V2_LUT_BITS)) as usize;
                let e = lut[idx];
                let out_byte = if e.len != 0 {
                    if e.len as u32 > br.bits_avail() {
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
                    br.consume(e.len as u32);
                    e.symbol
                } else {
                    // Rare code > 12 bits: walk the flat node array.
                    let mut node_idx: i16 = 0;
                    while !flat[node_idx as usize].is_leaf {
                        if br.bits_avail() == 0 {
                            br.refill();
                            if br.bits_avail() == 0 {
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
                        }
                        let bit = (br.peek() >> 63) as u8;
                        br.consume(1);
                        node_idx = if bit == 0 {
                            flat[node_idx as usize].left
                        } else {
                            flat[node_idx as usize].right
                        };
                        if !(0..MAX_TREE_NODES as i16).contains(&node_idx) {
                            return Err(huff_err!("Corrupted flat Huffman traversal state."));
                        }
                    }
                    flat[node_idx as usize].symbol
                };

                out_buf.push(out_byte);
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

/// Optimized engine instance (64-bit accumulator + 12-bit LUT) — writes
/// HUF1 (byte-identical to v1). Registered only under feature `v2`.
#[cfg(feature = "v2")]
pub static ENGINE_V2: HuffEngine = HuffEngine {
    name: "v2",
    description: "64-bit accumulator, packed codes, 4-way histogram & 12-bit flat LUT",
    format_version: HUFF_FMT_HUF1,
    analyze: v2_analyze,
    encode_stream: v2_encode_stream,
    decode_stream: v2_decode_stream,
};

#[cfg(test)]
mod tests {
    use super::*;
    use crate::huffman::{build_huffman_tree, generate_codes};

    /// Returns true iff packed fast codes match bit-by-bit codes exactly
    /// (codes >64 bits must carry the length-0 slow marker).
    fn fast_matches_slow(root: &HuffmanNode) -> bool {
        let (fast, max_len) = build_fast_codes(Some(root));
        let slow = generate_codes(Some(root));
        if max_len as usize != slow.iter().map(|c| c.len()).max().unwrap_or(0) {
            return false;
        }
        for (s, fc) in fast.iter().enumerate() {
            if slow[s].is_empty() {
                if fc.length != 0 {
                    return false;
                }
                continue;
            }
            if slow[s].len() > 64 {
                if fc.length != 0 {
                    return false;
                }
                continue;
            }
            if fc.length as usize != slow[s].len() {
                return false;
            }
            let mut want: u64 = 0;
            for &b in &slow[s].bits {
                want = (want << 1) | b as u64;
            }
            if fc.bits != want {
                return false;
            }
        }
        true
    }

    /// Checks packed codes, flat tree, and LUT against known trees
    /// (the C `test_fast_tables` checks).
    #[test]
    fn fast_tables_match() {
        // "aabbc": freqs a=2,b=2,c=1
        let mut freq = [0u64; MAX_SYMBOLS];
        freq[b'a' as usize] = 2;
        freq[b'b' as usize] = 2;
        freq[b'c' as usize] = 1;
        let root = build_huffman_tree(&freq).unwrap();
        assert!(fast_matches_slow(&root), "fast codes == slow codes");

        let flat = build_flat_tree(Some(&root));
        assert!(!flat[0].is_leaf, "flat root is internal");
        let leaves = flat.iter().filter(|n| n.is_leaf).count();
        assert_eq!(leaves, 3, "flat tree has 3 leaves");

        let lut = fill_lut(Some(&root));
        assert!(
            lut.iter()
                .all(|e| (1..=V2_LUT_BITS as u8).contains(&e.len) && b"abc".contains(&e.symbol)),
            "LUT fully populated for shallow tree"
        );

        // NULL safety equivalents.
        let (fast, max_len) = build_fast_codes(None);
        assert_eq!(max_len, 0);
        assert!(fast.iter().all(|c| c.length == 0));
        let lut = fill_lut(None);
        assert!(lut.iter().all(|e| e.len == 0), "LUT NULL tree zeroed");
    }

    /// Checks fast==slow on a deep Fibonacci tree (codes >64 bits exercise
    /// the length-0 slow marker).
    #[test]
    fn fast_codes_deep_tree() {
        let mut freq = [0u64; MAX_SYMBOLS];
        let (mut a, mut b) = (1u64, 1u64);
        for s in 0..40usize {
            freq[65 + s] = a.max(1);
            let next = a.saturating_add(b);
            a = b;
            b = next;
        }
        let root = build_huffman_tree(&freq).unwrap();
        assert!(fast_matches_slow(&root));
    }
}
