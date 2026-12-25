//! Buffered MSB-first bitstream I/O (`bitstream.c` in the C version).
//!
//! Bits are packed most-significant-first within each byte: the first bit
//! written becomes bit 7 of the byte. This is the exact packing the C
//! `BitWriter`/`BitReader` produce, so payloads are byte-identical.

use std::io::{self, Read, Write};

use crate::IO_BUFFER_SIZE;
use crate::error::{Result, huff_err};

/// Buffered MSB-first bit writer over any [`Write`] sink.
///
/// Mirrors the C `BitWriter`: finished bytes accumulate in a 64 KiB buffer
/// flushed to the sink when full; [`BitWriter::flush`] zero-pads the final
/// partial byte on the right and reports how many pad bits were added.
pub struct BitWriter<W: Write> {
    /// Destination byte stream.
    writer: W,
    /// Finished bytes waiting for the sink (>= 64 KiB flush threshold).
    buf: Vec<u8>,
    /// Partial byte being assembled (bits so far in the low end).
    cur_byte: u8,
    /// Number of bits currently packed into `cur_byte` (0..7).
    bit_count: u8,
}

impl<W: Write> BitWriter<W> {
    /// Creates a writer over `writer` with an empty buffer.
    pub fn new(writer: W) -> Self {
        BitWriter {
            writer,
            buf: Vec::with_capacity(IO_BUFFER_SIZE),
            cur_byte: 0,
            bit_count: 0,
        }
    }

    /// Appends one bit (only the low bit is used), MSB-first.
    ///
    /// When the partial byte reaches 8 bits it is queued into the buffer;
    /// a full 64 KiB buffer is written to the sink immediately. Returns an
    /// error only if that flush write fails.
    pub fn write_bit(&mut self, bit: u8) -> Result<()> {
        self.cur_byte = (self.cur_byte << 1) | (bit & 1);
        self.bit_count += 1;
        if self.bit_count == 8 {
            self.buf.push(self.cur_byte);
            self.cur_byte = 0;
            self.bit_count = 0;
            if self.buf.len() == IO_BUFFER_SIZE {
                self.writer.write_all(&self.buf)?;
                self.buf.clear();
            }
        }
        Ok(())
    }

    /// Appends every bit of a codeword (each entry must be 0 or 1).
    ///
    /// Equivalent to looping [`BitWriter::write_bit`] over the code; the
    /// encoder calls this per input byte.
    pub fn write_code(&mut self, bits: &[u8]) -> Result<()> {
        for &b in bits {
            self.write_bit(b)?;
        }
        Ok(())
    }

    /// Flushes any partial byte (zero-padded on the right) plus buffered
    /// bytes to the sink and returns the 0..7 pad bits added to the final
    /// byte (0 when already byte-aligned, or when nothing was written).
    pub fn flush(&mut self) -> Result<u8> {
        let mut pad: u8 = 0;
        if self.bit_count > 0 {
            pad = 8 - self.bit_count;
            self.buf.push(self.cur_byte << pad);
            self.cur_byte = 0;
            self.bit_count = 0;
        }
        if !self.buf.is_empty() {
            self.writer.write_all(&self.buf)?;
            self.buf.clear();
        }
        self.writer.flush()?;
        Ok(pad)
    }

    /// Returns the underlying sink (after [`BitWriter::flush`], e.g. to
    /// close/finalize the file).
    pub fn into_inner(self) -> W {
        self.writer
    }
}

/// Buffered MSB-first bit reader over any [`Read`] source.
///
/// Mirrors the C `BitReader`: bytes are pulled from the source in 64 KiB
/// chunks on demand and consumed MSB-first.
pub struct BitReader<R: Read> {
    /// Source byte stream.
    reader: R,
    /// Current chunk of source bytes.
    buf: Vec<u8>,
    /// Read position of the next chunk byte to load from `buf`.
    buf_pos: usize,
    /// Current byte being consumed bit-by-bit.
    cur_byte: u8,
    /// Number of valid bytes in the current chunk of `buf`.
    loaded: usize,
    /// Unread bits remaining in `cur_byte` (0..8).
    bits_remaining: u8,
    /// True once a read error (not clean EOF) has been observed.
    io_error: bool,
    /// True once the source signalled EOF (no more bytes will arrive).
    eof: bool,
}

impl<R: Read> BitReader<R> {
    /// Creates a reader over `reader` with an empty buffer.
    pub fn new(reader: R) -> Self {
        BitReader {
            reader,
            buf: vec![0u8; IO_BUFFER_SIZE],
            buf_pos: 0,
            cur_byte: 0,
            loaded: 0,
            bits_remaining: 0,
            io_error: false,
            eof: false,
        }
    }

    /// Reads the next bit (MSB-first).
    ///
    /// Returns `Ok(Some(bit))` for a bit, `Ok(None)` at clean EOF, and
    /// `Err` on an I/O error (which also sets the internal `io_error` flag
    /// distinguished by [`BitReader::verify_clean_eof`]'s callers).
    pub fn read_bit(&mut self) -> Result<Option<u8>> {
        let bit = self.read_bit_inner()?;
        Ok(bit)
    }

    /// Core bit read shared by [`BitReader::read_bit`]; records I/O errors
    /// in `io_error` before propagating them.
    fn read_bit_inner(&mut self) -> Result<Option<u8>> {
        if self.bits_remaining == 0 {
            if self.eof {
                return Ok(None);
            }
            if self.buf_pos >= self.loaded_len() {
                match self.reader.read(&mut self.buf) {
                    Ok(0) => {
                        self.eof = true;
                        return Ok(None);
                    }
                    Ok(n) => {
                        self.loaded = n;
                        self.buf_pos = 0;
                    }
                    Err(e) => {
                        self.io_error = true;
                        return Err(e.into());
                    }
                }
            }
            self.cur_byte = self.buf[self.buf_pos];
            self.buf_pos += 1;
            self.bits_remaining = 8;
        }
        let bit = (self.cur_byte >> (self.bits_remaining - 1)) & 1;
        self.bits_remaining -= 1;
        Ok(Some(bit))
    }

    /// Number of valid bytes in the current source chunk.
    fn loaded_len(&self) -> usize {
        self.loaded
    }

    /// Verifies strict stream-end alignment after decoding: exactly
    /// `expected_padding` zero bits remain in the final byte and no unread
    /// or trailing bytes follow in the archive.
    ///
    /// Mirrors `bitreader_verify_clean_eof` in C, including the probe read
    /// past the buffered bytes. Consumes `self`; on success the underlying
    /// reader is at EOF.
    pub fn verify_clean_eof(mut self, expected_padding: u8) -> Result<R> {
        if self.bits_remaining != expected_padding {
            return Err(huff_err!(
                "Corrupted bitstream (expected {} padding bits, found {}).",
                expected_padding,
                self.bits_remaining
            ));
        }
        if expected_padding > 0 {
            let mask: u8 = (1u16 << expected_padding) as u8 - 1;
            if self.cur_byte & mask != 0 {
                return Err(huff_err!("Corrupted bitstream (non-zero padding bits)."));
            }
        }
        if self.buf_pos < self.loaded {
            return Err(huff_err!("Corrupted archive (unexpected trailing data)."));
        }
        if !self.eof {
            let mut extra = [0u8; 1];
            match self.reader.read(&mut extra) {
                Ok(0) => {}
                Ok(_) => {
                    return Err(huff_err!(
                        "Corrupted archive (extra bytes past end of payload)."
                    ));
                }
                Err(e) => {
                    return Err(huff_err!(
                        "I/O read error while checking end of archive: {e}"
                    ));
                }
            }
        }
        Ok(self.reader)
    }

    /// Whether an I/O error was recorded during reads (vs. clean EOF).
    pub fn io_error(&self) -> bool {
        self.io_error
    }
}

/// Buffered 64-bit-accumulator bit writer over any [`Write`] sink — the
/// v2/v3 fast writer (`BitWriter64` in C).
///
/// Codes are pushed LSB-aligned (`bits` carries the code value in its low
/// `len` bits, 1..=64) into an MSB-aligned accumulator; whole 64-bit
/// words are emitted big-endian. The emitted bytes are identical to the
/// per-bit [`BitWriter`]'s because both pack MSB-first.
pub struct BitWriter64<W: Write> {
    /// Destination byte stream.
    writer: W,
    /// Finished bytes waiting for the sink (>= 64 KiB flush threshold).
    buf: Vec<u8>,
    /// Valid bits packed at the MSB end (`[63 .. 64-bit_count]`).
    accum: u64,
    /// Number of valid bits currently in `accum` (0..=64).
    bit_count: u32,
}

impl<W: Write> BitWriter64<W> {
    /// Creates a writer over `writer` with an empty accumulator and buffer.
    pub fn new(writer: W) -> Self {
        BitWriter64 {
            writer,
            buf: Vec::with_capacity(IO_BUFFER_SIZE),
            accum: 0,
            bit_count: 0,
        }
    }

    /// Pushes `len` LSB-aligned bits (1..=64) into the MSB-aligned
    /// accumulator, flushing a whole big-endian word when full.
    ///
    /// Every shift stays in 0..63 by construction (the Rust analogue of
    /// C's zero-UB discipline). Errors only if a buffer flush write fails.
    pub fn write_bits(&mut self, bits: u64, len: u32) -> Result<()> {
        if !(1..=64).contains(&len) {
            return Err(crate::error::huff_err!(
                "Invalid bit count {} for 64-bit writer.",
                len
            ));
        }
        if self.bit_count == 64 {
            if self.buf.len() + 8 > IO_BUFFER_SIZE {
                self.writer.write_all(&self.buf)?;
                self.buf.clear();
            }
            let mut word = [0u8; 8];
            crate::util::put_u64_be(&mut word, self.accum);
            self.buf.extend_from_slice(&word);
            self.accum = 0;
            self.bit_count = 0;
        }
        let room = 64 - self.bit_count; // strictly 1..=64
        if len <= room {
            self.accum |= bits << (room - len); // shift strictly 0..63
            self.bit_count += len;
        } else {
            let rem = len - room; // strictly 1..63
            self.accum |= bits >> rem; // shift strictly 1..63
            if self.buf.len() + 8 > IO_BUFFER_SIZE {
                self.writer.write_all(&self.buf)?;
                self.buf.clear();
            }
            let mut word = [0u8; 8];
            crate::util::put_u64_be(&mut word, self.accum);
            self.buf.extend_from_slice(&word);
            self.accum = bits << (64 - rem); // shift strictly 1..63
            self.bit_count = rem;
        }
        Ok(())
    }

    /// Flushes whole bytes plus one zero-padded final byte from the
    /// accumulator and returns the 0..7 pad bits added to the final byte
    /// (0 when already byte-aligned, or when nothing was written).
    pub fn flush(&mut self) -> Result<u8> {
        let mut pad: u8 = 0;
        while self.bit_count >= 8 {
            if self.buf.len() == IO_BUFFER_SIZE {
                self.writer.write_all(&self.buf)?;
                self.buf.clear();
            }
            self.buf.push((self.accum >> 56) as u8);
            self.accum <<= 8;
            self.bit_count -= 8;
        }
        if self.bit_count > 0 {
            if self.buf.len() == IO_BUFFER_SIZE {
                self.writer.write_all(&self.buf)?;
                self.buf.clear();
            }
            pad = (8 - self.bit_count) as u8;
            self.buf.push((self.accum >> 56) as u8);
            self.accum = 0;
            self.bit_count = 0;
        }
        if !self.buf.is_empty() {
            self.writer.write_all(&self.buf)?;
            self.buf.clear();
        }
        self.writer.flush()?;
        Ok(pad)
    }

    /// Seeds the accumulator/bit-count directly (the Rust analogue of C
    /// assigning `bw->accum`/`bw->bit_count` before the final flush, used
    /// by the register-local encoder loop in `engine_v2`).
    pub fn seed(&mut self, accum: u64, bit_count: u32) {
        self.accum = accum;
        self.bit_count = bit_count;
    }

    /// Returns the underlying sink (after [`BitWriter64::flush`]).
    pub fn into_inner(self) -> W {
        self.writer
    }
}

/// Buffered 64-bit-accumulator bit reader over any [`Read`] source — the
/// v2/v3 fast reader (`BitReader64` in C).
///
/// Unread bits sit at the MSB end of `accum`; [`BitReader64::peek`] exposes
/// the next-bits window for LUT / canonical-range decoding and
/// [`BitReader64::consume`] drops consumed top bits. Refill tops the
/// accumulator up from a 64 KiB chunk buffer with a bulk 8-byte fast path.
pub struct BitReader64<R: Read> {
    /// Source byte stream.
    reader: R,
    /// Current chunk of source bytes.
    buf: Vec<u8>,
    /// Read position of the next chunk byte to load into the accumulator.
    buf_pos: usize,
    /// Number of valid bytes in the current chunk of `buf`.
    loaded: usize,
    /// Unread bits at the MSB end (`[63 .. 64-bits_avail]`); the low bits
    /// below `bits_avail` are always zero (padding never fabricated).
    accum: u64,
    /// Number of unread bits currently in `accum` (0..=64).
    bits_avail: u32,
    /// True once the source signalled EOF (no more bytes will arrive).
    eof: bool,
    /// True once a genuine read error (not clean EOF) has been observed.
    io_error: bool,
}

impl<R: Read> BitReader64<R> {
    /// Creates a reader over `reader` with an empty accumulator and buffer.
    pub fn new(reader: R) -> Self {
        BitReader64 {
            reader,
            buf: vec![0u8; IO_BUFFER_SIZE],
            buf_pos: 0,
            loaded: 0,
            accum: 0,
            bits_avail: 0,
            eof: false,
            io_error: false,
        }
    }

    /// Refills the accumulator toward 64 bits (bulk 8-byte fast path).
    ///
    /// Every consumed byte is accounted in `buf_pos`; unused low bits are
    /// masked to zero so `bits_avail` honestly reports only real payload
    /// bits — padding accounting in the clean-EOF audit stays exact.
    /// Mirrors `bitreader64_refill` in C (all shifts in 0..63).
    pub fn refill(&mut self) {
        if self.eof || self.bits_avail > 56 {
            return;
        }
        // Fast path: bulk 64-bit load when >= 8 bytes remain in buffer.
        if self.buf_pos + 8 <= self.loaded {
            let next = crate::util::get_u64_be(&self.buf[self.buf_pos..self.buf_pos + 8]);
            let consumed = ((64 - self.bits_avail) >> 3) as usize; // 1..8
            let new_bits = self.bits_avail + (consumed as u32) * 8; // 57..64
            let mask = if new_bits >= 64 {
                u64::MAX
            } else {
                u64::MAX << (64 - new_bits)
            };
            self.accum |= (next >> self.bits_avail) & mask;
            self.buf_pos += consumed;
            self.bits_avail = new_bits;
            return;
        }
        // Tail / refill path across buffer boundaries.
        while self.bits_avail <= 56 {
            if self.buf_pos >= self.loaded {
                match self.reader.read(&mut self.buf) {
                    Ok(0) => {
                        self.eof = true;
                        break;
                    }
                    Ok(n) => {
                        self.loaded = n;
                        self.buf_pos = 0;
                    }
                    Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                    Err(_) => {
                        self.io_error = true;
                        self.eof = true;
                        break;
                    }
                }
            }
            let byte = self.buf[self.buf_pos];
            self.buf_pos += 1;
            self.accum |= (byte as u64) << (56 - self.bits_avail);
            self.bits_avail += 8;
        }
    }

    /// The current accumulator value (MSB-aligned unread bits).
    ///
    /// The next unread bit is bit 63; a `len`-bit code peek is
    /// `peek() >> (64 - len)`.
    pub fn peek(&self) -> u64 {
        self.accum
    }

    /// Number of unread bits currently in the accumulator (0..=64).
    pub fn bits_avail(&self) -> u32 {
        self.bits_avail
    }

    /// Whether an I/O error was recorded during refills (vs. clean EOF).
    pub fn io_error(&self) -> bool {
        self.io_error
    }

    /// Whether the source has signalled EOF.
    pub fn is_eof(&self) -> bool {
        self.eof
    }

    /// Consumes `len` bits from the accumulator (0..=64; the caller
    /// guarantees `len <= bits_avail`). Consuming 64 bits zeroes the
    /// accumulator instead of shifting by 64.
    pub fn consume(&mut self, len: u32) {
        if len >= 64 {
            self.accum = 0;
        } else {
            self.accum <<= len;
        }
        self.bits_avail -= len;
    }

    /// Verifies strict stream-end alignment: exactly `expected_padding`
    /// zero bits remain and no trailing data follows. Consumes `self`;
    /// on success the underlying reader is at EOF.
    pub fn verify_clean_eof(mut self, expected_padding: u8) -> Result<R> {
        if self.io_error {
            return Err(crate::error::huff_err!(
                "Read error while decompressing archive."
            ));
        }
        if self.bits_avail != expected_padding as u32 {
            return Err(crate::error::huff_err!(
                "Corrupted bitstream (expected {} padding bits, found {}).",
                expected_padding,
                self.bits_avail
            ));
        }
        if expected_padding > 0 && (self.accum >> (64 - expected_padding as u32)) != 0 {
            return Err(crate::error::huff_err!(
                "Corrupted bitstream (non-zero padding bits)."
            ));
        }
        if self.buf_pos < self.loaded {
            return Err(crate::error::huff_err!(
                "Corrupted archive (unexpected trailing data)."
            ));
        }
        if !self.eof {
            let mut extra = [0u8; 1];
            match self.reader.read(&mut extra) {
                Ok(0) => {}
                Ok(_) => {
                    return Err(crate::error::huff_err!(
                        "Corrupted archive (extra bytes past end of payload)."
                    ));
                }
                Err(e) => {
                    return Err(crate::error::huff_err!(
                        "I/O read error while checking end of archive: {e}"
                    ));
                }
            }
        }
        Ok(self.reader)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{self, Cursor};

    /// Writes `bits` ("0"/"1" chars) into an in-memory Vec, returning
    /// `(bytes, padding)` from the flush.
    fn write_bits(bits: &str) -> (Vec<u8>, u8) {
        let mut bw = BitWriter::new(Vec::new());
        for c in bits.chars() {
            bw.write_bit((c as u8) - b'0').unwrap();
        }
        let pad = bw.flush().unwrap();
        (bw.into_inner(), pad)
    }

    /// Checks empty flush, aligned flush (pad 0), and pad-5 flush packing.
    #[test]
    fn writer_padding_and_packing() {
        let (bytes, pad) = write_bits("");
        assert!(bytes.is_empty() && pad == 0);

        let (bytes, pad) = write_bits("10110010");
        assert_eq!(pad, 0);
        assert_eq!(bytes, [0xB2]);

        let (bytes, pad) = write_bits("101");
        assert_eq!(pad, 5);
        assert_eq!(bytes, [0xA0]);
    }

    /// Checks the 9-bit round-trip and every clean-EOF rejection.
    #[test]
    fn reader_round_trip_and_eof_rules() {
        let (bytes, pad) = write_bits("101100101");
        assert_eq!(bytes.len(), 2);
        assert_eq!(pad, 7);

        let mut br = BitReader::new(Cursor::new(bytes.clone()));
        for expect in "101100101".chars() {
            assert_eq!(br.read_bit().unwrap(), Some((expect as u8) - b'0'));
        }
        assert!(br.verify_clean_eof(7).is_ok());

        // Wrong expected padding.
        let mut br = BitReader::new(Cursor::new(bytes.clone()));
        for _ in 0..9 {
            br.read_bit().unwrap();
        }
        assert!(br.verify_clean_eof(3).is_err());

        // Non-zero padding bits (0x80 -> 0x81 flips the last pad bit).
        let corrupt = vec![0xB2u8, 0x81];
        let mut br = BitReader::new(Cursor::new(corrupt));
        for _ in 0..9 {
            br.read_bit().unwrap();
        }
        assert!(br.verify_clean_eof(7).is_err());

        // Trailing garbage byte past the payload.
        let mut trailing = bytes.clone();
        trailing.push(0x00);
        let mut br = BitReader::new(Cursor::new(trailing));
        for _ in 0..9 {
            br.read_bit().unwrap();
        }
        assert!(br.verify_clean_eof(7).is_err());
    }

    /// Checks clean-EOF reading past the end does not set `io_error`.
    #[test]
    fn read_past_eof_is_clean() {
        let mut br = BitReader::new(Cursor::new(vec![0xFFu8]));
        for _ in 0..8 {
            assert_eq!(br.read_bit().unwrap(), Some(1));
        }
        assert_eq!(br.read_bit().unwrap(), None);
        assert!(!br.io_error());
    }

    /// Checks the 64-bit writer/reader round-trip (the C `test_bitstream64`
    /// vector: 64-bit word, then 1/7/3-bit codes, pad 5), agreement with the
    /// per-bit writer, and every clean-EOF rejection.
    #[test]
    fn bitstream64_round_trip_and_eof() {
        // Same codes as the C test: UINT64_MAX/64, 1/1, 0x55/7, 0/3 -> pad 5.
        let mut bw = BitWriter64::new(Vec::new());
        bw.write_bits(u64::MAX, 64).unwrap();
        bw.write_bits(1, 1).unwrap();
        bw.write_bits(0x55, 7).unwrap();
        bw.write_bits(0, 3).unwrap();
        assert_eq!(bw.flush().unwrap(), 5);
        let bytes = bw.into_inner();
        assert_eq!(bytes.len(), 10);

        // Byte-identical to the per-bit writer over the same bit string.
        let bitstr = format!("{:064b}1{:07b}000", u64::MAX, 0x55u64);
        assert_eq!(write_bits(&bitstr).0, bytes);

        let mut br = BitReader64::new(Cursor::new(bytes.clone()));
        let want: [(u64, u32); 4] = [(u64::MAX, 64), (1, 1), (0x55, 7), (0, 3)];
        for (bits, len) in want {
            while br.bits_avail() < len && !br.is_eof() && !br.io_error() {
                br.refill();
            }
            assert!(br.bits_avail() >= len, "enough bits buffered");
            let got = if len >= 64 {
                br.peek()
            } else {
                br.peek() >> (64 - len)
            };
            assert_eq!(got, bits);
            br.consume(len);
        }
        assert!(br.verify_clean_eof(5).is_ok());

        // Wrong padding count.
        let mut br = BitReader64::new(Cursor::new(bytes.clone()));
        while br.bits_avail() < 64 && !br.is_eof() {
            br.refill();
        }
        br.consume(64);
        while br.bits_avail() < 11 && !br.is_eof() {
            br.refill();
        }
        br.consume(11);
        assert!(br.verify_clean_eof(3).is_err());

        // Trailing garbage byte.
        let mut trailing = bytes.clone();
        trailing.push(0x00);
        let mut br = BitReader64::new(Cursor::new(trailing));
        br.refill();
        while br.bits_avail() >= 64 {
            br.consume(64);
            br.refill();
        }
        // Drain to the end, then audit must fail on the extra byte.
        br.consume(br.bits_avail());
        assert!(br.verify_clean_eof(5).is_err());

        // Invalid lengths are rejected, never UB-shifted.
        let mut bw = BitWriter64::new(Vec::new());
        assert!(bw.write_bits(1, 0).is_err());
        assert!(bw.write_bits(1, 65).is_err());
    }

    /// Checks a reader over a failing source records `io_error`.
    #[test]
    fn bitstream64_read_error_is_recorded() {
        struct Failing;
        impl Read for Failing {
            /// Always fails, simulating a mid-stream I/O error.
            fn read(&mut self, _buf: &mut [u8]) -> io::Result<usize> {
                Err(io::Error::other("boom"))
            }
        }
        let mut br = BitReader64::new(Failing);
        br.refill();
        assert!(br.io_error());
        assert!(br.verify_clean_eof(0).is_err());
    }

    /// Checks a reader over a failing source reports an error, not EOF.
    #[test]
    fn read_error_is_reported() {
        struct Failing;
        impl Read for Failing {
            /// Always fails, simulating a mid-stream I/O error.
            fn read(&mut self, _buf: &mut [u8]) -> io::Result<usize> {
                Err(io::Error::other("boom"))
            }
        }
        let mut br = BitReader::new(Failing);
        assert!(br.read_bit().is_err());
        assert!(br.io_error());
    }
}
