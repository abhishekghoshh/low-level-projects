//! Portable little-endian serialization helpers (`util.c` in the C version).
//!
//! The `.huf` format stores every multi-byte integer little-endian so
//! archives are identical on little- and big-endian hosts. These helpers
//! use explicit shifts/masks rather than aliasing a struct's memory, which
//! is both portable and free of padding/alignment surprises.

/// Serializes `val` as two little-endian bytes into `dst[0..2]`.
///
/// Least-significant byte first, matching `put_u16_le` in C. Panics only if
/// `dst` has fewer than 2 bytes — callers always pass fixed header buffers.
pub fn put_u16_le(dst: &mut [u8], val: u16) {
    dst[0] = (val & 0xFF) as u8;
    dst[1] = ((val >> 8) & 0xFF) as u8;
}

/// Serializes `val` as eight little-endian bytes into `dst[0..8]`.
///
/// Least-significant byte first, matching `put_u64_le` in C.
pub fn put_u64_le(dst: &mut [u8], val: u64) {
    for (i, b) in dst.iter_mut().take(8).enumerate() {
        *b = ((val >> (8 * i)) & 0xFF) as u8;
    }
}

/// Deserializes a little-endian `u16` from the first two bytes of `src`.
///
/// Exact inverse of [`put_u16_le`]; `src` must have at least 2 bytes.
pub fn get_u16_le(src: &[u8]) -> u16 {
    (src[0] as u16) | ((src[1] as u16) << 8)
}

/// Deserializes a little-endian `u64` from the first eight bytes of `src`.
///
/// Exact inverse of [`put_u64_le`]; `src` must have at least 8 bytes.
pub fn get_u64_le(src: &[u8]) -> u64 {
    let mut val: u64 = 0;
    for (i, &b) in src.iter().take(8).enumerate() {
        val |= (b as u64) << (8 * i);
    }
    val
}

/// Serializes `val` as eight big-endian bytes into `dst[0..8]`.
///
/// Most-significant byte first — the byte order of the 64-bit bitstream
/// words in the v2/v3 engines (`put_u64_be` in C). `dst` must have at
/// least 8 bytes.
pub fn put_u64_be(dst: &mut [u8], val: u64) {
    for (i, b) in dst.iter_mut().take(8).enumerate() {
        *b = ((val >> (56 - 8 * i)) & 0xFF) as u8;
    }
}

/// Deserializes a big-endian `u64` from the first eight bytes of `src`.
///
/// Exact inverse of [`put_u64_be`]; `src` must have at least 8 bytes.
pub fn get_u64_be(src: &[u8]) -> u64 {
    let mut val: u64 = 0;
    for (i, &b) in src.iter().take(8).enumerate() {
        val |= (b as u64) << (56 - 8 * i);
    }
    val
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Checks the `0x1234 -> {0x34, 0x12}` byte order and u16 extremes.
    #[test]
    fn u16_round_trips_and_byte_order() {
        let mut buf = [0u8; 8];
        put_u16_le(&mut buf, 0x1234);
        assert_eq!([buf[0], buf[1]], [0x34, 0x12]);
        assert_eq!(get_u16_le(&buf), 0x1234);
        put_u16_le(&mut buf, 0);
        assert_eq!(get_u16_le(&buf), 0);
        put_u16_le(&mut buf, 0xFFFF);
        assert_eq!(get_u16_le(&buf), 0xFFFF);
    }

    /// Checks LSB-first u64 layout and u64 extremes.
    #[test]
    fn u64_round_trips_and_byte_order() {
        let mut buf = [0u8; 8];
        put_u64_le(&mut buf, 0x0102_0304_0506_0708);
        assert_eq!(buf, [0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01]);
        assert_eq!(get_u64_le(&buf), 0x0102_0304_0506_0708);
        put_u64_le(&mut buf, 0);
        assert_eq!(get_u64_le(&buf), 0);
        put_u64_le(&mut buf, u64::MAX);
        assert_eq!(get_u64_le(&buf), u64::MAX);
    }

    /// Checks MSB-first u64 layout (v2/v3 bitstream words) and extremes;
    /// the byte order matches the C test vector `0x0123456789ABCDEF`.
    #[test]
    fn u64_be_round_trips_and_byte_order() {
        let mut buf = [0u8; 8];
        put_u64_be(&mut buf, 0x0123_4567_89AB_CDEF);
        assert_eq!(buf, [0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF]);
        assert_eq!(get_u64_be(&buf), 0x0123_4567_89AB_CDEF);
        put_u64_be(&mut buf, 0);
        assert_eq!(get_u64_be(&buf), 0);
        put_u64_be(&mut buf, u64::MAX);
        assert_eq!(get_u64_be(&buf), u64::MAX);
    }
}
