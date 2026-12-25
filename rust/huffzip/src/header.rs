//! `.huf` header serialization and strict validation (`header.c` in C).
//!
//! Both container formats share the fixed 48-byte prefix (magic, version,
//! padding bits, LE symbol count, LE original size, SHA-256); only the
//! codec metadata after it differs:
//!
//! - **HUF1** (`"HUF1"`, version 1): `symbol_count` entries of
//!   `symbol u8` + `freq u64` (LE), sorted strictly ascending by symbol —
//!   48 + 9·N bytes on disk (up to 2352).
//! - **HUF2** (`"HUF2"`, version 2): a dense `code_lengths[256]` array
//!   (0 = absent, 1..=56) — a 304-byte header, or exactly 48 bytes for an
//!   empty file (the table is omitted when `original_size == 0`).
//!
//! All integers are little-endian. See `docs/02-file-format.md` for the
//! byte-for-byte spec.

use std::io::{Read, Write};

use crate::engine_v3::limit_code_lengths;
use crate::error::{HuffError, Result, huff_err};
use crate::huffman::{HuffmanNode, extract_depths, generate_codes};
use crate::util::{get_u16_le, get_u64_le, put_u16_le, put_u64_le};
use crate::{
    FIXED_HDR_SIZE, HUF2_MAX_CODE_BITS, HUFF_FMT_HUF1, HUFF_FMT_HUF2, HUFF_MAGIC_V1, HUFF_MAGIC_V2,
    MAX_SYMBOLS, SHA256_LEN,
};

/// In-memory mirror of the on-disk header plus the per-format codec
/// metadata (mirrors the C `HuffHeader` struct).
///
/// `freq[s]` is the count of byte `s` (HUF1 on disk; Pass-1 counts in
/// RAM for both formats). `code_lengths[s]` is the canonical code length
/// for byte `s` in HUF2 (0 = absent, 1..=56). `version` mirrors
/// `format_version` for legacy callers/tests.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HuffHeader {
    /// Format version: [`HUFF_FMT_HUF1`] (1) or [`HUFF_FMT_HUF2`] (2).
    /// Legacy alias of `format_version`, as in C.
    pub version: u8,
    /// Container format version (1 = HUF1, 2 = HUF2).
    pub format_version: u8,
    /// Unused trailing zero bits in the final payload byte (0..7).
    pub padding_bits: u8,
    /// Number of distinct byte values present (0..=256).
    pub symbol_count: u16,
    /// Exact uncompressed byte count of the original file.
    pub original_size: u64,
    /// Raw 32-byte SHA-256 digest of the original input.
    pub sha256: [u8; SHA256_LEN],
    /// Per-byte occurrence counts; entries of 0 are absent symbols.
    pub freq: [u64; MAX_SYMBOLS],
    /// HUF2 canonical code lengths (0 = absent, 1..=56).
    pub code_lengths: [u8; MAX_SYMBOLS],
}

impl HuffHeader {
    /// Creates a zeroed HUF1 header (the legacy default, as in C tests
    /// that build HUF1 fixtures by hand).
    pub fn new() -> Self {
        HuffHeader {
            version: HUFF_FMT_HUF1,
            format_version: HUFF_FMT_HUF1,
            padding_bits: 0,
            symbol_count: 0,
            original_size: 0,
            sha256: [0u8; SHA256_LEN],
            freq: [0u64; MAX_SYMBOLS],
            code_lengths: [0u8; MAX_SYMBOLS],
        }
    }

    /// Creates a zeroed header for container `format_version`
    /// (1 = HUF1, 2 = HUF2) — the driver sets this from the engine.
    pub fn for_format(format_version: u8) -> Self {
        HuffHeader {
            version: format_version,
            format_version,
            ..HuffHeader::new()
        }
    }
}

impl Default for HuffHeader {
    /// Delegates to [`HuffHeader::new`] (HUF1 preset).
    fn default() -> Self {
        HuffHeader::new()
    }
}

/// On-disk header size for `hdr`'s format: 48 + codec_meta — HUF1:
/// 48 + 9·N; HUF2: 304 (or 48 for an empty file). Mirrors
/// `huff_header_byte_size` in C.
pub fn huff_header_byte_size(hdr: &HuffHeader) -> u64 {
    if hdr.format_version == HUFF_FMT_HUF1 {
        FIXED_HDR_SIZE as u64 + 9 * hdr.symbol_count as u64
    } else if hdr.format_version == HUFF_FMT_HUF2 {
        FIXED_HDR_SIZE as u64
            + if hdr.original_size > 0 {
                MAX_SYMBOLS as u64
            } else {
                0
            }
    } else {
        FIXED_HDR_SIZE as u64
    }
}

/// Prepares on-disk metadata + padding/payload size for compression
/// (mirrors `huff_prepare_header` in C).
///
/// HUF1 lengths come from `generate_codes`; HUF2 lengths come from tree
/// depths, clamped to [`HUF2_MAX_CODE_BITS`] with Kraft equality
/// restored by [`limit_code_lengths`] when the cap binds, then copied
/// into `hdr.code_lengths`. Shared overflow-safe padding math fills
/// `hdr.padding_bits`. Returns the exact payload byte count.
pub fn huff_prepare_header(hdr: &mut HuffHeader, root: Option<&HuffmanNode>) -> Result<u64> {
    hdr.padding_bits = 0;
    hdr.version = hdr.format_version;
    if hdr.original_size == 0 {
        return Ok(0);
    }
    let root = root.ok_or_else(|| huff_err!("Internal header preparation without a tree."))?;

    let mut lengths = [0u16; MAX_SYMBOLS];
    if hdr.format_version == HUFF_FMT_HUF1 {
        let codes = generate_codes(Some(root));
        for s in 0..MAX_SYMBOLS {
            lengths[s] = codes[s].len() as u16;
        }
    } else if hdr.format_version == HUFF_FMT_HUF2 {
        if root.is_leaf {
            lengths[root.symbol as usize] = 1;
        } else {
            let mut max_depth: u16 = 0;
            extract_depths(root, &mut lengths, 0, &mut max_depth);
            if max_depth as usize > HUF2_MAX_CODE_BITS {
                limit_code_lengths(&mut lengths, &hdr.freq, HUF2_MAX_CODE_BITS as u32);
            }
        }
        for s in 0..MAX_SYMBOLS {
            hdr.code_lengths[s] = lengths[s] as u8;
        }
    } else {
        return Err(huff_err!(
            "Unsupported format version {}.",
            hdr.format_version
        ));
    }

    // Overflow-safe padding pre-computation (every term reduced mod 8).
    let mut total_bits_mod8: u64 = 0;
    let mut bit_acc: u64 = 0;
    let mut payload_bytes: u64 = 0;
    for s in 0..MAX_SYMBOLS {
        if hdr.freq[s] > 0 {
            let len = lengths[s] as u64;
            total_bits_mod8 = (total_bits_mod8 + (hdr.freq[s] % 8) * (len % 8)) % 8;
            payload_bytes += (hdr.freq[s] / 8) * len;
            bit_acc += (hdr.freq[s] % 8) * len;
        }
    }
    payload_bytes += bit_acc.div_ceil(8);
    hdr.padding_bits = if total_bits_mod8 == 0 {
        0
    } else {
        (8 - total_bits_mod8) as u8
    };
    Ok(payload_bytes)
}

/// Writes the fixed 48-byte header followed by the format's codec_meta:
/// HUF1 sorted `(symbol, freq)` pairs, HUF2 the dense `code_lengths[256]`
/// (omitted for empty files). Mirrors `write_header` in C.
pub fn write_header<W: Write>(writer: &mut W, hdr: &HuffHeader) -> Result<()> {
    let mut fixed = [0u8; FIXED_HDR_SIZE];
    if hdr.format_version == HUFF_FMT_HUF1 {
        fixed[0..4].copy_from_slice(&HUFF_MAGIC_V1);
    } else if hdr.format_version == HUFF_FMT_HUF2 {
        fixed[0..4].copy_from_slice(&HUFF_MAGIC_V2);
    } else {
        return Err(huff_err!(
            "Unknown container format {}.",
            hdr.format_version
        ));
    }
    fixed[4] = hdr.format_version;
    fixed[5] = hdr.padding_bits;
    put_u16_le(&mut fixed[6..8], hdr.symbol_count);
    put_u64_le(&mut fixed[8..16], hdr.original_size);
    fixed[16..48].copy_from_slice(&hdr.sha256);
    writer
        .write_all(&fixed)
        .map_err(|e| huff_err!("Failed to write archive header: {e}"))?;

    if hdr.format_version == HUFF_FMT_HUF1 {
        // Serialize frequency entries sorted by ascending byte value.
        let mut entry = [0u8; 9];
        for (s, &f) in hdr.freq.iter().enumerate() {
            if f > 0 {
                entry[0] = s as u8;
                put_u64_le(&mut entry[1..9], f);
                writer
                    .write_all(&entry)
                    .map_err(|e| huff_err!("Failed to write HUF1 frequency table: {e}"))?;
            }
        }
    } else if hdr.original_size > 0 {
        writer
            .write_all(&hdr.code_lengths)
            .map_err(|e| huff_err!("Failed to write HUF2 code-length table: {e}"))?;
    }
    Ok(())
}

/// Reads exactly `buf.len()` bytes, returning the `short_msg` error if the
/// reader ends early. Distinguishes a clean short read (EOF) from a genuine
/// I/O error, mirroring C's `fread` + `ferror` checks.
fn read_exact_or<R: Read + ?Sized>(reader: &mut R, buf: &mut [u8], short_msg: &str) -> Result<()> {
    let mut filled = 0usize;
    while filled < buf.len() {
        match reader.read(&mut buf[filled..]) {
            Ok(0) => return Err(huff_err!("{short_msg}")),
            Ok(n) => filled += n,
            Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(HuffError::Io(e)),
        }
    }
    Ok(())
}

/// Reads the HUF1 frequency-table meta and strictly validates it:
/// strictly ascending non-duplicate symbols, non-zero frequencies,
/// overflow-safe summation, `sum(freq) == original_size`.
fn read_huf1_meta<R: Read + ?Sized>(reader: &mut R, hdr: &mut HuffHeader) -> Result<()> {
    let mut prev_symbol: i32 = -1;
    let mut freq_sum: u64 = 0;
    let mut entry = [0u8; 9];
    for _ in 0..hdr.symbol_count {
        read_exact_or(
            reader,
            &mut entry,
            "Truncated or unreadable HUF1 frequency table.",
        )?;
        let sym = entry[0];
        let f = get_u64_le(&entry[1..9]);
        if (sym as i32) <= prev_symbol {
            return Err(huff_err!(
                "Corrupted HUF1 table (unsorted or duplicate symbol)."
            ));
        }
        if f == 0 {
            return Err(huff_err!("Corrupted HUF1 table (zero frequency entry)."));
        }
        if f > u64::MAX - freq_sum {
            return Err(huff_err!("Corrupted HUF1 table (frequency sum overflow)."));
        }
        hdr.freq[sym as usize] = f;
        freq_sum += f;
        prev_symbol = sym as i32;
    }
    if freq_sum != hdr.original_size {
        return Err(huff_err!(
            "Corrupted HUF1 header (frequency sum {} != original_size {}).",
            freq_sum,
            hdr.original_size
        ));
    }
    Ok(())
}

/// Reads the HUF2 code-length meta and strictly validates it: every
/// length ≤ [`HUF2_MAX_CODE_BITS`], nonzero count == `symbol_count`,
/// single-symbol length must be 1, and exact integer Kraft equality
/// `sum(2^(56-L)) == 2^56` (incomplete/over-subscribed tables are
/// rejected before any payload is decoded).
fn read_huf2_meta<R: Read + ?Sized>(reader: &mut R, hdr: &mut HuffHeader) -> Result<()> {
    if hdr.original_size == 0 {
        return Ok(()); // Empty file carries no code-length table.
    }
    read_exact_or(
        reader,
        &mut hdr.code_lengths,
        "Truncated or unreadable HUF2 code-length table.",
    )?;

    let mut active_count: u16 = 0;
    let mut single_len: u8 = 0;
    for (s, &len) in hdr.code_lengths.iter().enumerate() {
        if len as usize > HUF2_MAX_CODE_BITS {
            return Err(huff_err!(
                "Corrupted HUF2 table (symbol {} length {} exceeds max {}).",
                s,
                len,
                HUF2_MAX_CODE_BITS
            ));
        }
        if len > 0 {
            active_count += 1;
            single_len = len;
        }
    }
    if active_count != hdr.symbol_count {
        return Err(huff_err!(
            "Corrupted HUF2 table (active symbols {} != header symbol_count {}).",
            active_count,
            hdr.symbol_count
        ));
    }
    if active_count == 1 {
        if single_len != 1 {
            return Err(huff_err!(
                "Corrupted HUF2 table (single-symbol code length must be 1)."
            ));
        }
        return Ok(());
    }

    // Exact Kraft equality, overflow-safe accumulation.
    let target: u64 = 1u64 << HUF2_MAX_CODE_BITS;
    let mut kraft_sum: u64 = 0;
    for &len in hdr.code_lengths.iter() {
        if len > 0 {
            let weight = 1u64 << (HUF2_MAX_CODE_BITS - len as usize);
            if weight > target - kraft_sum {
                return Err(huff_err!(
                    "Corrupted HUF2 table (over-subscribed Kraft sum)."
                ));
            }
            kraft_sum += weight;
        }
    }
    if kraft_sum != target {
        return Err(huff_err!(
            "Corrupted HUF2 table (incomplete canonical prefix tree)."
        ));
    }
    Ok(())
}

/// Reads and strictly validates a HUF1 or HUF2 header + codec_meta.
///
/// Dispatches on magic (`"HUF1"`/`"HUF2"`), cross-checks the version byte
/// against the magic, then applies the format's strict meta checks.
/// Mirrors `read_header` in C.
pub fn read_header<R: Read + ?Sized>(reader: &mut R) -> Result<HuffHeader> {
    let mut fixed = [0u8; FIXED_HDR_SIZE];
    read_exact_or(
        reader,
        &mut fixed,
        "Invalid or truncated compressed file (header too short).",
    )?;

    let expected_ver = if fixed[0..4] == HUFF_MAGIC_V1 {
        HUFF_FMT_HUF1
    } else if fixed[0..4] == HUFF_MAGIC_V2 {
        HUFF_FMT_HUF2
    } else {
        return Err(huff_err!(
            "Not a valid HUF1/HUF2 archive (bad magic bytes)."
        ));
    };
    let format_version = fixed[4];
    if format_version != expected_ver {
        return Err(huff_err!(
            "Header magic/version mismatch (expected version {}, found {}).",
            expected_ver,
            format_version
        ));
    }
    let padding_bits = fixed[5];
    if padding_bits > 7 {
        return Err(huff_err!(
            "Corrupted header (invalid padding_bits={}).",
            padding_bits
        ));
    }
    let symbol_count = get_u16_le(&fixed[6..8]);
    if symbol_count > MAX_SYMBOLS as u16 {
        return Err(huff_err!(
            "Corrupted header (symbol_count={} exceeds 256).",
            symbol_count
        ));
    }
    let original_size = get_u64_le(&fixed[8..16]);
    let mut sha256 = [0u8; SHA256_LEN];
    sha256.copy_from_slice(&fixed[16..48]);

    if (symbol_count == 0 && original_size != 0) || (symbol_count != 0 && original_size == 0) {
        return Err(huff_err!(
            "Corrupted header (symbol_count inconsistent with original_size)."
        ));
    }
    if original_size == 0 && padding_bits != 0 {
        return Err(huff_err!(
            "Corrupted header (non-zero padding for empty file)."
        ));
    }

    let mut hdr = HuffHeader {
        version: format_version,
        format_version,
        padding_bits,
        symbol_count,
        original_size,
        sha256,
        freq: [0u64; MAX_SYMBOLS],
        code_lengths: [0u8; MAX_SYMBOLS],
    };
    if format_version == HUFF_FMT_HUF1 {
        read_huf1_meta(reader, &mut hdr)?;
    } else {
        read_huf2_meta(reader, &mut hdr)?;
    }
    Ok(hdr)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    /// Builds the canonical valid test header: `a=2, b=3`, size 5, pad 2,
    /// digest bytes `0,1,2,...,31` (the C test's fixture).
    fn valid_header() -> HuffHeader {
        let mut hdr = HuffHeader::new();
        hdr.padding_bits = 2;
        hdr.symbol_count = 2;
        hdr.original_size = 5;
        for (i, b) in hdr.sha256.iter_mut().enumerate() {
            *b = i as u8;
        }
        hdr.freq[b'a' as usize] = 2;
        hdr.freq[b'b' as usize] = 3;
        hdr
    }

    /// Builds a valid HUF2 header: four symbols of length 2 (Kraft-exact),
    /// size 5, pad 2, digest bytes `0,3,6,...` (as in the C engine test).
    fn valid_huf2_header() -> HuffHeader {
        let mut hdr = HuffHeader::for_format(HUFF_FMT_HUF2);
        hdr.symbol_count = 4;
        hdr.original_size = 5;
        hdr.padding_bits = 2;
        for (i, b) in hdr.sha256.iter_mut().enumerate() {
            *b = (i * 3) as u8;
        }
        for &s in b"abcd" {
            hdr.code_lengths[s as usize] = 2;
        }
        hdr
    }

    /// Serializes a header into an in-memory byte vector.
    fn header_bytes(hdr: &HuffHeader) -> Vec<u8> {
        let mut v = Vec::new();
        write_header(&mut v, hdr).unwrap();
        v
    }

    /// Returns true iff `read_header` accepts `bytes`.
    fn try_read(bytes: &[u8]) -> bool {
        read_header(&mut Cursor::new(bytes)).is_ok()
    }

    /// Checks the field-for-field round-trip and the empty-file header.
    #[test]
    fn round_trip_and_empty() {
        let hdr = valid_header();
        let bytes = header_bytes(&hdr);
        assert_eq!(bytes.len(), FIXED_HDR_SIZE + 9 * 2);
        // Spot-check the exact fixed layout bytes.
        assert_eq!(&bytes[0..4], b"HUF1");
        assert_eq!(bytes[4], 1);
        assert_eq!(bytes[5], 2);
        assert_eq!(get_u16_le(&bytes[6..8]), 2);
        assert_eq!(get_u64_le(&bytes[8..16]), 5);

        let back = read_header(&mut Cursor::new(&bytes)).unwrap();
        assert_eq!(back, hdr);

        let empty = HuffHeader::new();
        let bytes = header_bytes(&empty);
        assert_eq!(bytes.len(), FIXED_HDR_SIZE);
        let back = read_header(&mut Cursor::new(&bytes)).unwrap();
        assert_eq!(back, empty);
    }

    /// Checks every documented HUF1 header rejection path.
    #[test]
    fn rejections() {
        let hdr = valid_header();

        let mut b = header_bytes(&hdr);
        b[0] = b'X';
        assert!(!try_read(&b), "bad magic");

        let mut b = header_bytes(&hdr);
        b[4] = 99;
        assert!(!try_read(&b), "bad version");

        let mut b = header_bytes(&hdr);
        b[5] = 8;
        assert!(!try_read(&b), "padding > 7");

        let b = header_bytes(&hdr);
        assert!(!try_read(&b[..FIXED_HDR_SIZE - 1]), "truncated header");
        assert!(!try_read(&b[..FIXED_HDR_SIZE + 4]), "truncated freq table");

        // Unsorted: swap the two 9-byte entries.
        let mut b = header_bytes(&hdr);
        b[FIXED_HDR_SIZE..FIXED_HDR_SIZE + 18].rotate_left(9);
        assert!(!try_read(&b), "unsorted symbols");

        // Duplicate symbol.
        let mut b = header_bytes(&hdr);
        b[FIXED_HDR_SIZE + 9] = b'a';
        assert!(!try_read(&b), "duplicate symbol");

        // Zero frequency.
        let mut b = header_bytes(&hdr);
        for x in &mut b[FIXED_HDR_SIZE + 1..FIXED_HDR_SIZE + 9] {
            *x = 0;
        }
        assert!(!try_read(&b), "zero frequency");

        // Frequency-sum mismatch.
        let mut b = header_bytes(&hdr);
        b[FIXED_HDR_SIZE + 1] += 1;
        assert!(!try_read(&b), "freq-sum mismatch");

        // Count/size inconsistency (count=2, size=0).
        let mut bad = valid_header();
        bad.original_size = 0;
        assert!(!try_read(&header_bytes(&bad)), "count/size inconsistency");

        // Non-zero padding for an empty file.
        let mut bad = HuffHeader::new();
        bad.padding_bits = 3;
        assert!(!try_read(&header_bytes(&bad)), "empty-file padding");

        // symbol_count = 257.
        let mut b = header_bytes(&hdr);
        b[6] = 0x01;
        b[7] = 0x01;
        assert!(!try_read(&b), "symbol_count > 256");

        // Frequencies that overflow u64 when summed. Craft raw bytes
        // directly so the sum-overflow guard is exercised in isolation:
        let mut raw = header_bytes(&valid_header());
        put_u64_le(&mut raw[FIXED_HDR_SIZE + 1..FIXED_HDR_SIZE + 9], u64::MAX);
        put_u64_le(&mut raw[FIXED_HDR_SIZE + 10..FIXED_HDR_SIZE + 18], 1);
        assert!(!try_read(&raw), "frequency sum overflow");
    }

    /// Checks the HUF2 304-byte header round-trip and the empty 48-byte
    /// form, plus `huff_header_byte_size` for both formats.
    #[test]
    fn huf2_round_trips_and_sizes() {
        let hdr = valid_huf2_header();
        let bytes = header_bytes(&hdr);
        assert_eq!(bytes.len(), 304);
        assert_eq!(huff_header_byte_size(&hdr), 304);
        assert_eq!(&bytes[0..4], b"HUF2");
        assert_eq!(bytes[4], 2);

        let back = read_header(&mut Cursor::new(&bytes)).unwrap();
        assert_eq!(back, hdr);
        assert_eq!(back.format_version, HUFF_FMT_HUF2);
        assert_eq!(back.version, HUFF_FMT_HUF2);
        assert_eq!(back.code_lengths[b'd' as usize], 2);

        // Empty HUF2 archive: just the 48-byte fixed prefix.
        let empty = HuffHeader::for_format(HUFF_FMT_HUF2);
        assert_eq!(huff_header_byte_size(&empty), 48);
        let bytes = header_bytes(&empty);
        assert_eq!(bytes.len(), FIXED_HDR_SIZE);
        assert_eq!(read_header(&mut Cursor::new(&bytes)).unwrap(), empty);

        // HUF1 size helper: 48 + 9*N (2352 max at N=256).
        let mut full = HuffHeader::new();
        full.symbol_count = 256;
        assert_eq!(huff_header_byte_size(&full), 2352);
    }

    /// Checks every documented HUF2 rejection path: incomplete Kraft,
    /// over-subscription, length > 56, active-count mismatch,
    /// single-symbol length != 1, magic/version mismatch, truncation.
    #[test]
    fn huf2_rejections() {
        // Incomplete Kraft: a=1, b=2 only (sum = 3/4 of target).
        let mut bad = HuffHeader::for_format(HUFF_FMT_HUF2);
        bad.symbol_count = 2;
        bad.original_size = 3;
        bad.code_lengths[b'a' as usize] = 1;
        bad.code_lengths[b'b' as usize] = 2;
        assert!(!try_read(&header_bytes(&bad)), "incomplete Kraft");

        // Over-subscribed: three length-1 codes (sum = 3/2 of target).
        let mut over = HuffHeader::for_format(HUFF_FMT_HUF2);
        over.symbol_count = 3;
        over.original_size = 3;
        for &s in b"abc" {
            over.code_lengths[s as usize] = 1;
        }
        assert!(!try_read(&header_bytes(&over)), "over-subscribed Kraft");

        // Length exceeding the 56-bit cap.
        let mut toolong = valid_huf2_header();
        toolong.code_lengths[b'a' as usize] = 57;
        assert!(!try_read(&header_bytes(&toolong)), "length > 56");

        // Active-count mismatch (count says 2, table has 4).
        let mut mismatch = valid_huf2_header();
        mismatch.symbol_count = 2;
        assert!(!try_read(&header_bytes(&mismatch)), "active-count mismatch");

        // Single symbol with length != 1.
        let mut single = HuffHeader::for_format(HUFF_FMT_HUF2);
        single.symbol_count = 1;
        single.original_size = 3;
        single.code_lengths[b'a' as usize] = 2;
        assert!(!try_read(&header_bytes(&single)), "single-symbol length 2");

        // Magic/version mismatch: HUF2 magic with version byte 1.
        let mut b = header_bytes(&valid_huf2_header());
        b[4] = 1;
        assert!(!try_read(&b), "magic/version mismatch");

        // Truncated code-length table.
        let b = header_bytes(&valid_huf2_header());
        assert!(
            !try_read(&b[..FIXED_HDR_SIZE + 100]),
            "truncated HUF2 table"
        );
    }

    /// Checks `huff_prepare_header` for HUF1 (padding from generated
    /// codes) and HUF2 (depths incl. the single-symbol length-1 rule and
    /// len(codes) padding math).
    #[test]
    fn prepare_header_padding_math() {
        use crate::huffman::build_huffman_tree;

        // HUF1: a=5,b=2,c=1,d=1 -> codes 1,00,010,011 -> 15 bits -> pad 1,
        // payload 2 bytes (the oracle worked example).
        let mut freq = [0u64; MAX_SYMBOLS];
        freq[b'a' as usize] = 5;
        freq[b'b' as usize] = 2;
        freq[b'c' as usize] = 1;
        freq[b'd' as usize] = 1;
        let root = build_huffman_tree(&freq).unwrap();
        let mut hdr = HuffHeader::new();
        hdr.symbol_count = 4;
        hdr.original_size = 9;
        hdr.freq = freq;
        assert_eq!(huff_prepare_header(&mut hdr, Some(&root)).unwrap(), 2);
        assert_eq!(hdr.padding_bits, 1);

        // HUF2: same tree -> depths a=1,b=2,c=3,d=3 (canonical lengths).
        let mut hdr2 = HuffHeader::for_format(HUFF_FMT_HUF2);
        hdr2.symbol_count = 4;
        hdr2.original_size = 9;
        hdr2.freq = freq;
        assert_eq!(huff_prepare_header(&mut hdr2, Some(&root)).unwrap(), 2);
        assert_eq!(hdr2.padding_bits, 1);
        assert_eq!(hdr2.code_lengths[b'a' as usize], 1);
        assert_eq!(hdr2.code_lengths[b'b' as usize], 2);
        assert_eq!(hdr2.code_lengths[b'c' as usize], 3);
        assert_eq!(hdr2.code_lengths[b'd' as usize], 3);

        // Single symbol: HUF2 length 1, pad from 7 copies -> 7 bits, pad 1.
        let mut freq1 = [0u64; MAX_SYMBOLS];
        freq1[b'A' as usize] = 7;
        let root1 = build_huffman_tree(&freq1).unwrap();
        let mut hdr3 = HuffHeader::for_format(HUFF_FMT_HUF2);
        hdr3.symbol_count = 1;
        hdr3.original_size = 7;
        hdr3.freq = freq1;
        assert_eq!(huff_prepare_header(&mut hdr3, Some(&root1)).unwrap(), 1);
        assert_eq!(hdr3.code_lengths[b'A' as usize], 1);
        assert_eq!(hdr3.padding_bits, 1);
    }
}
