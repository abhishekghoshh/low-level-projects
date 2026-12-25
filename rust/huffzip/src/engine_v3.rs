//! Canonical Huffman engine v3 (`engine_v3.c` in C): HUF2 container,
//! treeless decode.
//!
//! Writes compact HUF2 archives: the 48-byte fixed prefix is shared with
//! HUF1 (magic `"HUF2"`, version 2), followed by a dense
//! `code_lengths[256]` (omitted for empty files) instead of HUF1's
//! `(symbol, freq)` table. Compression still builds the deterministic
//! tree to measure optimal depths, caps them at
//! [`HUF2_MAX_CODE_BITS`] = 56 with exact Kraft equality, then assigns
//! canonical codes (length asc, symbol asc). Decoding never allocates a
//! Huffman tree node: ≤12-bit codes hit the 8 KiB LUT, 13..56-bit codes
//! compare against `first_code[]`/`first_sym[]` ranges.
//!
//! The canonical-table builders ([`extract_depths`] lives in
//! [`crate::huffman`]; [`limit_code_lengths`], [`build_canonical_table`],
//! [`fill_canonical_lut`], [`CanonicalTable`] live here) compile
//! unconditionally — `header.rs` needs `limit_code_lengths` for
//! `huff_prepare_header` — while the engine instance registers only
//! under feature `v3` (mirroring C, where the helpers are unguarded and
//! only `ENGINE_V3` is wrapped in `ENABLE_ENGINE_V3`).

#[cfg(feature = "v3")]
use std::io::{Read, Write};
#[cfg(feature = "v3")]
use std::path::Path;

#[cfg(feature = "v3")]
use crate::IO_BUFFER_SIZE;
#[cfg(feature = "v3")]
use crate::bitstream::BitReader64;
#[cfg(feature = "v3")]
use crate::engine::HuffEngine;
use crate::engine_v2::{FastCode, LutEntry, V2_LUT_BITS, V2_LUT_SIZE};
#[cfg(feature = "v3")]
use crate::engine_v2::{
    decode_single_symbol_fast, encode_single_symbol_fast, encode_with_fast_codes,
};
#[cfg(feature = "v3")]
use crate::error::{Result, huff_err};
#[cfg(feature = "v3")]
use crate::header::HuffHeader;
#[cfg(feature = "v3")]
use crate::huffman::HuffmanNode;
#[cfg(feature = "v3")]
use crate::sha256::analyze_input_v2;
use crate::{HUF2_MAX_CODE_BITS, MAX_SYMBOLS};
#[cfg(feature = "v3")]
use crate::{HUFF_FMT_HUF2, SHA256_LEN};

/// Canonical decode tables derived purely from code lengths, mirroring
/// the C `CanonicalTable` struct.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CanonicalTable {
    /// First canonical code per length (index 0 unused).
    pub first_code: [u64; HUF2_MAX_CODE_BITS + 1],
    /// Symbols per length (index 0 unused).
    pub bl_count: [u16; HUF2_MAX_CODE_BITS + 1],
    /// First sorted-symbols index per length (index 0 unused).
    pub first_sym: [u16; HUF2_MAX_CODE_BITS + 1],
    /// Symbols ordered by (length asc, symbol asc).
    pub sorted_syms: [u8; MAX_SYMBOLS],
    /// Longest code (0 = empty).
    pub max_len: u8,
}

impl Default for CanonicalTable {
    /// Creates an all-zero (empty) canonical table.
    fn default() -> Self {
        CanonicalTable {
            first_code: [0; HUF2_MAX_CODE_BITS + 1],
            bl_count: [0; HUF2_MAX_CODE_BITS + 1],
            first_sym: [0; HUF2_MAX_CODE_BITS + 1],
            sorted_syms: [0; MAX_SYMBOLS],
            max_len: 0,
        }
    }
}

/// Clamps lengths to `max_bits` preserving exact Kraft equality (≥2
/// symbols), mirroring `limit_code_lengths` in C exactly — tie-breaks
/// included, so generated HUF2 bytes match the C reference:
///
/// - every length > `max_bits` is clamped to `max_bits`;
/// - over-subscription (`Σ2^(max−L) > 2^max`) deepens the longest,
///   then lowest-frequency, eligible symbol one bit at a time;
/// - under-subscription shortens the highest-frequency symbol whose
///   shortening gain fits the deficit.
///
/// Single-symbol tables (length 1) are intentionally untouched.
pub fn limit_code_lengths(
    lengths: &mut [u16; MAX_SYMBOLS],
    freq: &[u64; MAX_SYMBOLS],
    max_bits: u32,
) {
    let target: u64 = 1u64 << max_bits;
    let mut kraft: u64 = 0;
    for len in lengths.iter_mut() {
        if *len > 0 {
            if *len as u32 > max_bits {
                *len = max_bits as u16;
            }
            kraft += 1u64 << (max_bits - *len as u32);
        }
    }

    // Resolve over-subscription by deepening longest eligible symbol.
    while kraft > target {
        let mut best: i32 = -1;
        for s in 0..MAX_SYMBOLS {
            if lengths[s] > 0
                && (lengths[s] as u32) < max_bits
                && (best < 0
                    || lengths[s] > lengths[best as usize]
                    || (lengths[s] == lengths[best as usize] && freq[s] < freq[best as usize]))
            {
                best = s as i32;
            }
        }
        if best < 0 {
            break; // No eligible symbol (degenerate); validation catches it.
        }
        let b = best as usize;
        lengths[b] += 1;
        kraft -= 1u64 << (max_bits - lengths[b] as u32);
    }

    // Reclaim under-subscription by shortening the highest-frequency
    // symbol whose gain fits the deficit.
    while kraft < target {
        let deficit = target - kraft;
        let mut best: i32 = -1;
        for s in 0..MAX_SYMBOLS {
            if lengths[s] > 1 {
                let gain = 1u64 << (max_bits - lengths[s] as u32);
                if gain <= deficit && (best < 0 || freq[s] > freq[best as usize]) {
                    best = s as i32;
                }
            }
        }
        if best < 0 {
            break;
        }
        let b = best as usize;
        let gain = 1u64 << (max_bits - lengths[b] as u32);
        lengths[b] -= 1;
        kraft += gain;
    }
}

/// Builds canonical tables (and optionally packed encoder codes),
/// mirroring `build_canonical_table` in C. Canonical order: (length
/// ascending, symbol ascending); code starts at 0, increments per
/// symbol, shifts left between lengths.
pub fn build_canonical_table(
    code_lengths: &[u8; MAX_SYMBOLS],
    mut out_fast_codes: Option<&mut [FastCode; MAX_SYMBOLS]>,
) -> CanonicalTable {
    let mut canon = CanonicalTable::default();
    if let Some(fast) = out_fast_codes.as_deref_mut() {
        fast.fill(FastCode::default());
    }
    for &len in code_lengths.iter() {
        if len > 0 {
            canon.bl_count[len as usize] += 1;
            if len > canon.max_len {
                canon.max_len = len;
            }
        }
    }

    let mut sym_off: u16 = 0;
    let mut write_pos = [0u16; HUF2_MAX_CODE_BITS + 1];
    for len in 1..=canon.max_len as usize {
        canon.first_sym[len] = sym_off;
        write_pos[len] = sym_off;
        sym_off += canon.bl_count[len];
    }

    let mut code: u64 = 0;
    let mut next_code = [0u64; HUF2_MAX_CODE_BITS + 1];
    for len in 1..=canon.max_len as usize {
        canon.first_code[len] = code;
        next_code[len] = code;
        code = (code + canon.bl_count[len] as u64) << 1;
    }

    for (s, &len) in code_lengths.iter().enumerate() {
        if len > 0 {
            let pos = write_pos[len as usize];
            canon.sorted_syms[pos as usize] = s as u8;
            write_pos[len as usize] += 1;
            if let Some(fast) = out_fast_codes.as_deref_mut() {
                fast[s] = FastCode {
                    bits: next_code[len as usize],
                    length: len,
                };
                next_code[len as usize] += 1;
            }
        }
    }
    canon
}

/// Fills the 12-bit LUT from canonical tables (`len == 0` slots take the
/// treeless slow path). Mirrors `fill_canonical_lut` in C.
pub fn fill_canonical_lut(canon: &CanonicalTable) -> [LutEntry; V2_LUT_SIZE] {
    let mut lut = [LutEntry::default(); V2_LUT_SIZE];
    let lut_max = (canon.max_len as usize).min(V2_LUT_BITS);
    for len in 1..=lut_max {
        let shift = (V2_LUT_BITS - len) as u32;
        let count = 1u32 << shift;
        let sym_idx = canon.first_sym[len] as usize;
        for (c, k) in (canon.first_code[len]..).zip(0..canon.bl_count[len]) {
            let base = (c << shift) as usize;
            let e = LutEntry {
                symbol: canon.sorted_syms[sym_idx + k as usize],
                len: len as u8,
            };
            for j in 0..count {
                lut[base + j as usize] = e;
            }
        }
    }
    lut
}

/* ------------------------------------------------------------------ */
/* v3 engine callbacks (HUF2)                                          */
/* ------------------------------------------------------------------ */

/// v3 Pass 1: delegate to the shared 4-way analyzer.
#[cfg(feature = "v3")]
fn v3_analyze(reader: &mut dyn Read) -> Result<([u64; MAX_SYMBOLS], u64, [u8; SHA256_LEN])> {
    analyze_input_v2(reader)
}

/// v3 Pass 2: canonical packed-code encode via the 64-bit accumulator.
/// Codes derive strictly from `hdr.code_lengths` (the tree only measured
/// depths during header preparation): all HUF2 codes are ≤56 bits, so
/// the packed fast path always applies.
#[allow(clippy::too_many_arguments)]
#[cfg(feature = "v3")]
fn v3_encode_stream(
    input: &mut dyn Read,
    output: &mut dyn Write,
    _root: Option<&HuffmanNode>,
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let mut fast_codes = [FastCode::default(); MAX_SYMBOLS];
    let _canon = build_canonical_table(&hdr.code_lengths, Some(&mut fast_codes));
    if hdr.symbol_count == 1 {
        encode_single_symbol_fast(input, output, hdr, in_path, out_path)
    } else {
        encode_with_fast_codes(input, output, &fast_codes, hdr, in_path, out_path)
    }
}

/// v3 decode: 12-bit LUT fast path + treeless canonical slow path.
/// Never builds a tree node. Codes >12 bits compare the top `len`
/// accumulator bits against `first_code[len]` ranges.
#[allow(clippy::too_many_arguments)]
#[cfg(feature = "v3")]
fn v3_decode_stream(
    input: &mut dyn Read,
    output: &mut dyn Write,
    _root: Option<&HuffmanNode>,
    hdr: &HuffHeader,
    in_path: &Path,
    out_path: &Path,
) -> Result<()> {
    let mut br = BitReader64::new(&mut *input);

    if hdr.original_size > 0 {
        let canon = build_canonical_table(&hdr.code_lengths, None);
        if hdr.symbol_count == 1 {
            let only_sym = canon.sorted_syms[0];
            decode_single_symbol_fast(
                &mut br,
                output,
                only_sym,
                hdr.original_size,
                in_path,
                out_path,
            )?;
        } else {
            let lut = fill_canonical_lut(&canon);
            let mut out_buf: Vec<u8> = Vec::with_capacity(IO_BUFFER_SIZE);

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
                    // Treeless canonical decode for codes in 13..56 bits.
                    if br.bits_avail() < canon.max_len as u32 && !br.is_eof() {
                        br.refill();
                    }
                    let mut matched: Option<u8> = None;
                    for len in (V2_LUT_BITS + 1)..=canon.max_len as usize {
                        if len as u32 > br.bits_avail() {
                            break;
                        }
                        if canon.bl_count[len] == 0 {
                            continue;
                        }
                        let val = br.peek() >> (64 - len);
                        let first = canon.first_code[len];
                        if val >= first && val - first < canon.bl_count[len] as u64 {
                            let sym_pos = canon.first_sym[len] as usize + (val - first) as usize;
                            matched = Some(canon.sorted_syms[sym_pos]);
                            br.consume(len as u32);
                            break;
                        }
                    }
                    match matched {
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
                    }
                };

                out_buf.push(out_byte);
                if out_buf.len() == IO_BUFFER_SIZE {
                    output.write_all(&out_buf).map_err(|e| {
                        huff_err!("Write failure on '{}': {}", out_path.display(), e)
                    })?;
                    out_buf.clear();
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
    }

    let _ = br.verify_clean_eof(hdr.padding_bits)?;
    Ok(())
}

/// Canonical engine instance (HUF2, treeless decode). Registered only
/// under feature `v3`.
#[cfg(feature = "v3")]
pub static ENGINE_V3: HuffEngine = HuffEngine {
    name: "v3",
    description: "Canonical Huffman (compact HUF2 header, 64-bit accum, treeless LUT decode)",
    format_version: HUFF_FMT_HUF2,
    analyze: v3_analyze,
    encode_stream: v3_encode_stream,
    decode_stream: v3_decode_stream,
};

#[cfg(test)]
mod tests {
    use super::*;
    use crate::engine_v2::V2_LUT_SIZE;

    /// Checks canonical assignment + LUT prefixes against the known
    /// KAT: lengths a=1,b=2,c=3,d=3 -> codes a=0, b=10b, c=110b, d=111b
    /// (the C `test_canonical` vector).
    #[test]
    fn canonical_kat_and_lut() {
        let mut lengths = [0u8; MAX_SYMBOLS];
        lengths[b'a' as usize] = 1;
        lengths[b'b' as usize] = 2;
        lengths[b'c' as usize] = 3;
        lengths[b'd' as usize] = 3;

        let mut fast = [FastCode::default(); MAX_SYMBOLS];
        let canon = build_canonical_table(&lengths, Some(&mut fast));
        assert_eq!(
            (fast[b'a' as usize].bits, fast[b'a' as usize].length),
            (0, 1)
        );
        assert_eq!(
            (fast[b'b' as usize].bits, fast[b'b' as usize].length),
            (2, 2)
        );
        assert_eq!(
            (fast[b'c' as usize].bits, fast[b'c' as usize].length),
            (6, 3)
        );
        assert_eq!(
            (fast[b'd' as usize].bits, fast[b'd' as usize].length),
            (7, 3)
        );
        assert_eq!(canon.max_len, 3);
        assert_eq!(canon.bl_count[1], 1);
        assert_eq!(canon.bl_count[3], 2);

        let lut = fill_canonical_lut(&canon);
        assert_eq!((lut[0x000].symbol, lut[0x000].len), (b'a', 1));
        assert_eq!((lut[0x800].symbol, lut[0x800].len), (b'b', 2));
        assert_eq!((lut[0xC00].symbol, lut[0xC00].len), (b'c', 3));
        assert_eq!((lut[0xE00].symbol, lut[0xE00].len), (b'd', 3));
        let _ = V2_LUT_SIZE;
    }

    /// Checks Kraft limiting: over-deep lengths clamp to 56 and restore
    /// exact equality `sum(2^(56-L)) == 2^56` (the C test vector), and
    /// that well-formed ≤56 tables pass through untouched.
    #[test]
    fn kraft_limiting_restores_equality() {
        let mut deep = [0u16; MAX_SYMBOLS];
        let mut freq = [0u64; MAX_SYMBOLS];
        for s in 0..40usize {
            deep[65 + s] = (70 - s) as u16; // many > 56
            freq[65 + s] = 1u64 << (39 - s.min(39));
        }
        limit_code_lengths(&mut deep, &freq, HUF2_MAX_CODE_BITS as u32);
        let mut kraft: u64 = 0;
        for &len in deep.iter() {
            if len > 0 {
                assert!(len as usize <= HUF2_MAX_CODE_BITS, "bounded");
                kraft += 1u64 << (HUF2_MAX_CODE_BITS - len as usize);
            }
        }
        assert_eq!(kraft, 1u64 << HUF2_MAX_CODE_BITS, "Kraft equality restored");

        // A complete ≤56 table is untouched.
        let mut lens = [0u16; MAX_SYMBOLS];
        let mut f2 = [0u64; MAX_SYMBOLS];
        lens[b'a' as usize] = 1;
        lens[b'b' as usize] = 2;
        lens[b'c' as usize] = 3;
        lens[b'd' as usize] = 3;
        for &s in b"abcd" {
            f2[s as usize] = 1;
        }
        let before = lens;
        limit_code_lengths(&mut lens, &f2, HUF2_MAX_CODE_BITS as u32);
        assert_eq!(lens, before, "complete shallow table unchanged");

        // Single-symbol length 1 is untouched.
        let mut one = [0u16; MAX_SYMBOLS];
        one[b'A' as usize] = 1;
        let mut f3 = [0u64; MAX_SYMBOLS];
        f3[b'A' as usize] = 9;
        limit_code_lengths(&mut one, &f3, HUF2_MAX_CODE_BITS as u32);
        assert_eq!(one[b'A' as usize], 1);
    }
}
