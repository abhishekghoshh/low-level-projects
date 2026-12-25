//! SHA-256 helpers (`sha256.c` in the C version).
//!
//! The C port uses OpenSSL EVP; the Rust port uses the pure-Rust `sha2`
//! crate, which is the single external dependency. Digests are feature-
//! tagged-generic arrays converted to plain `[u8; 32]` at this boundary.

use sha2::{Digest, Sha256};
use std::fs::File;
use std::io::Read;
use std::path::Path;

use crate::error::{HuffError, Result, huff_err};
use crate::{IO_BUFFER_SIZE, SHA256_LEN};

/// Length of a SHA-256 digest in bytes (re-exported for convenience).
pub const DIGEST_LEN: usize = SHA256_LEN;

/// Formats a 32-byte digest as 64 lowercase hex digits.
///
/// Mirrors `print_sha256_hex` in C, but returns a `String` instead of
/// printing, so library code stays free of hidden stdout writes.
pub fn sha256_hex(hash: &[u8; SHA256_LEN]) -> String {
    let mut s = String::with_capacity(SHA256_LEN * 2);
    for b in hash {
        // Writing to a String is infallible for hex digits.
        use std::fmt::Write as _;
        let _ = write!(s, "{b:02x}");
    }
    s
}

/// Compares two digests in constant time (no early exit on mismatch).
///
/// A hand-rolled accumulator loop is used instead of `==` so the compare
/// does not leak the position of the first differing byte through timing,
/// matching OpenSSL's `CRYPTO_memcmp` in the C version. The loop always
/// runs over all 32 bytes regardless of where (or whether) they differ.
pub fn digests_equal(a: &[u8; SHA256_LEN], b: &[u8; SHA256_LEN]) -> bool {
    let mut acc: u8 = 0;
    for i in 0..SHA256_LEN {
        acc |= a[i] ^ b[i];
    }
    acc == 0
}

/// Computes the SHA-256 digest of a file by streaming it in 64 KiB chunks,
/// without loading the whole file into memory.
///
/// Mirrors `compute_file_sha256` in C. The open-failure message names the
/// path, matching the C diagnostic.
pub fn compute_file_sha256(path: &Path) -> Result<[u8; SHA256_LEN]> {
    let mut fp = File::open(path).map_err(|e| {
        huff_err!(
            "Cannot open '{}' for SHA-256 calculation: {}",
            path.display(),
            e
        )
    })?;
    hash_reader(&mut fp).map_err(|e| match e {
        HuffError::Io(ioe) => huff_err!("I/O read error on '{}': {}", path.display(), ioe),
        other => other,
    })
}

/// Hashes everything readable from `reader` (64 KiB chunks) and returns the
/// 32-byte digest. A short read is treated as EOF, as with `fread`.
pub fn hash_reader<R: Read + ?Sized>(reader: &mut R) -> Result<[u8; SHA256_LEN]> {
    hash_reader_chunked(reader, IO_BUFFER_SIZE)
}

/// Like [`hash_reader`] but with an explicit chunk size.
///
/// The chunk size does not affect the digest; it exists so the 64 KiB
/// streaming behaviour of the library can be exercised with tiny buffers
/// in tests (and to prove chunk-size independence).
pub fn hash_reader_chunked<R: Read + ?Sized>(
    reader: &mut R,
    chunk_size: usize,
) -> Result<[u8; SHA256_LEN]> {
    let mut hasher = Sha256::new();
    let mut buf = vec![0u8; chunk_size.max(1)];
    loop {
        let n = reader.read(&mut buf)?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    let out = hasher.finalize();
    let mut digest = [0u8; SHA256_LEN];
    digest.copy_from_slice(&out);
    Ok(digest)
}

/// Pass 1 of compression: stream `reader` once, simultaneously counting
/// `freq[256]`, the total byte count, and the SHA-256 digest.
///
/// Mirrors `analyze_input_file` in C, including the overflow-safe total:
/// if `total + n` would exceed `u64::MAX` the analysis fails cleanly
/// instead of wrapping. On success returns `(freq, total, digest)`.
pub fn analyze_input<R: Read + ?Sized>(
    reader: &mut R,
) -> Result<([u64; crate::MAX_SYMBOLS], u64, [u8; SHA256_LEN])> {
    analyze_input_chunked(reader, IO_BUFFER_SIZE)
}

/// Like [`analyze_input`] but with an explicit chunk size (see
/// [`hash_reader_chunked`] for why this seam exists).
pub fn analyze_input_chunked<R: Read + ?Sized>(
    reader: &mut R,
    chunk_size: usize,
) -> Result<([u64; crate::MAX_SYMBOLS], u64, [u8; SHA256_LEN])> {
    let mut freq = [0u64; crate::MAX_SYMBOLS];
    let mut total: u64 = 0;
    let mut hasher = Sha256::new();
    let mut buf = vec![0u8; chunk_size.max(1)];
    loop {
        let n = reader
            .read(&mut buf)
            .map_err(|e| huff_err!("Read failure while analyzing input file: {e}"))?;
        if n == 0 {
            break;
        }
        let n64 = n as u64;
        if n64 > u64::MAX - total {
            return Err(huff_err!("Input file size exceeds 64-bit limit."));
        }
        total += n64;
        for &b in &buf[..n] {
            freq[b as usize] += 1;
        }
        hasher.update(&buf[..n]);
    }
    let out = hasher.finalize();
    let mut digest = [0u8; SHA256_LEN];
    digest.copy_from_slice(&out);
    Ok((freq, total, digest))
}

/// Pass 1 (engine v2/v3): like [`analyze_input`] but with four interleaved
/// histograms (one per byte position mod 4), summed at the end.
///
/// Identical results to [`analyze_input`]; the split tables break the
/// store-to-load dependency chain when one byte value repeats
/// back-to-back. Mirrors `analyze_input_file_v2` in C.
pub fn analyze_input_v2<R: Read + ?Sized>(
    reader: &mut R,
) -> Result<([u64; crate::MAX_SYMBOLS], u64, [u8; SHA256_LEN])> {
    analyze_input_v2_chunked(reader, IO_BUFFER_SIZE)
}

/// Like [`analyze_input_v2`] but with an explicit chunk size (see
/// [`analyze_input_chunked`] for why this seam exists).
pub fn analyze_input_v2_chunked<R: Read + ?Sized>(
    reader: &mut R,
    chunk_size: usize,
) -> Result<([u64; crate::MAX_SYMBOLS], u64, [u8; SHA256_LEN])> {
    let mut hist = [[0u64; crate::MAX_SYMBOLS]; 4];
    let mut total: u64 = 0;
    let mut hasher = Sha256::new();
    let mut buf = vec![0u8; chunk_size.max(1)];
    loop {
        let n = reader
            .read(&mut buf)
            .map_err(|e| huff_err!("Read failure while analyzing input file: {e}"))?;
        if n == 0 {
            break;
        }
        let n64 = n as u64;
        if n64 > u64::MAX - total {
            return Err(huff_err!("Input file size exceeds 64-bit limit."));
        }
        total += n64;
        let mut i = 0;
        while i + 4 <= n {
            hist[0][buf[i] as usize] += 1;
            hist[1][buf[i + 1] as usize] += 1;
            hist[2][buf[i + 2] as usize] += 1;
            hist[3][buf[i + 3] as usize] += 1;
            i += 4;
        }
        while i < n {
            hist[0][buf[i] as usize] += 1;
            i += 1;
        }
        hasher.update(&buf[..n]);
    }
    let mut freq = [0u64; crate::MAX_SYMBOLS];
    for s in 0..crate::MAX_SYMBOLS {
        freq[s] = hist[0][s] + hist[1][s] + hist[2][s] + hist[3][s];
    }
    let out = hasher.finalize();
    let mut digest = [0u8; SHA256_LEN];
    digest.copy_from_slice(&out);
    Ok((freq, total, digest))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    /// Parses a 64-char lowercase hex string into 32 raw bytes.
    fn hex_to_bytes(hex: &str) -> [u8; SHA256_LEN] {
        let mut out = [0u8; SHA256_LEN];
        for i in 0..SHA256_LEN {
            out[i] = u8::from_str_radix(&hex[2 * i..2 * i + 2], 16).unwrap();
        }
        out
    }

    /// Checks the empty-string and `"abc"` well-known SHA-256 vectors.
    #[test]
    fn sha256_known_vectors() {
        let empty = hash_reader(&mut Cursor::new(&b""[..])).unwrap();
        assert_eq!(
            empty,
            hex_to_bytes("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")
        );
        assert_eq!(
            sha256_hex(&empty),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        );
        let abc = hash_reader(&mut Cursor::new(&b"abc"[..])).unwrap();
        assert_eq!(
            abc,
            hex_to_bytes("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
        );
    }

    /// Checks `analyze_input` freq/size/digest over `"aabbc"` and that the
    /// digest agrees with hashing the same bytes a second way.
    #[test]
    fn analyze_counts_and_hashes() {
        let data: &[u8] = b"aabbc";
        let (freq, size, digest) = analyze_input(&mut Cursor::new(data)).unwrap();
        assert_eq!(size, 5);
        assert_eq!(freq[b'a' as usize], 2);
        assert_eq!(freq[b'b' as usize], 2);
        assert_eq!(freq[b'c' as usize], 1);
        assert_eq!(freq[b'd' as usize], 0);
        let direct = hash_reader(&mut Cursor::new(data)).unwrap();
        assert_eq!(digest, direct);
    }

    /// Checks digest equality/inequality and hex formatting.
    #[test]
    fn digest_compare_and_hex() {
        let a = [7u8; SHA256_LEN];
        let b = [7u8; SHA256_LEN];
        let mut c = [7u8; SHA256_LEN];
        c[31] = 8;
        assert!(digests_equal(&a, &b));
        assert!(!digests_equal(&a, &c));
        assert_eq!(sha256_hex(&a), "07".repeat(32));
    }

    /// Checks the 4-way v2 analyzer agrees with the baseline analyzer on
    /// every chunking — the two Pass-1 implementations must be identical.
    #[test]
    fn analyze_v2_matches_baseline() {
        let data: Vec<u8> = (0..10_000u32).map(|i| (i % 251) as u8).collect();
        let base = analyze_input(&mut Cursor::new(&data)).unwrap();
        assert_eq!(analyze_input_v2(&mut Cursor::new(&data)).unwrap(), base);
        assert_eq!(
            analyze_input_v2_chunked(&mut Cursor::new(&data), 1).unwrap(),
            base
        );
        assert_eq!(
            analyze_input_v2_chunked(&mut Cursor::new(&data), 7).unwrap(),
            base
        );
    }

    /// Checks that the chunk size does not change analysis results.
    #[test]
    fn analyze_chunk_size_independent() {
        let data: Vec<u8> = (0..10_000u32).map(|i| (i % 251) as u8).collect();
        let big = analyze_input(&mut Cursor::new(&data)).unwrap();
        let small = analyze_input_chunked(&mut Cursor::new(&data), 1).unwrap();
        assert_eq!(big, small);
    }

    /// Checks that a missing file fails cleanly (no panic).
    #[test]
    fn compute_file_sha256_missing_fails() {
        let missing = Path::new("definitely-not-a-real-huffzip-test-file.bin");
        assert!(compute_file_sha256(missing).is_err());
    }
}
