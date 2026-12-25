//! huffzip — a lossless Huffman compressor/decompressor with SHA-256
//! verification, byte-compatible with the C `huffzip` implementation.
//!
//! Two container formats share an identical 48-byte fixed prefix (magic,
//! version, padding bits, LE symbol count, LE original size, SHA-256); only
//! the codec metadata after it differs:
//!
//! - **HUF1** (magic `"HUF1"`, version 1): sorted 9-byte `(symbol, freq)`
//!   entries (48 + 9·N bytes, up to 2352 bytes). The decoder rebuilds the
//!   deterministic `(freq, id)` Huffman tree from the frequency table.
//! - **HUF2** (magic `"HUF2"`, version 2): a dense `code_lengths[256]`
//!   array (304-byte header; 48 bytes for an empty file, which omits the
//!   table). Decoding is treeless canonical-table lookup.
//!
//! Three pluggable codec engines ([`engine`]) mirror the C `HuffEngine`
//! registry: **v1** (baseline HUF1, bit-by-bit/tree-walk), **v2**
//! (optimized HUF1 — 4-way histogram, packed codes, 64-bit accumulator,
//! 12-bit LUT + flat fallback — producing byte-identical HUF1 to v1), and
//! **v3** (canonical HUF2, the default engine when enabled). Engines plug
//! in/out at compile time via the Cargo features `v1`/`v2`/`v3`
//! (`default = ["v1", "v2", "v3"]`), mirroring C's `-DENABLE_ENGINE_VN=0`;
//! with none enabled the registry is empty and the verbs fail cleanly.
//!
//! Archives produced here are byte-identical to the C implementation's for
//! the matching engine, and vice versa. See `docs/02-file-format.md`.
//!
//! The library exposes the driver verbs ([`compress::compress_file`],
//! [`compress::decompress_file`], [`compress::verify_decompressed_file`],
//! plus the `*_with_engine` / `*_ex` format-aware variants) and the leaf
//! modules they are built from, mirroring the C project's "library objects
//! = everything except `main`" testability split. The binary in `main.rs`
//! is a thin CLI/menu shell over this library.

pub mod bitstream;
pub mod compress;
pub mod engine;
#[cfg(feature = "v1")]
pub mod engine_v1;
/// Engine v2 module: the shared fast helpers ([`engine_v2::FastCode`],
/// [`crate::bitstream::BitWriter64`]/`BitReader64` glue, LUT/flat builders)
/// compile unconditionally because `header.rs`/`engine_v3.rs` reuse them —
/// exactly as in C, where `engine_v2.c`'s helpers are guarded by
/// `ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3` but the *engine* only under
/// `v2`. (A v1-only build keeps the helpers but registers no v2 engine.)
pub mod engine_v2;
pub mod engine_v3;
pub mod error;
pub mod header;
pub mod huffman;
pub mod sha256;
pub mod util;

/// Magic bytes identifying a HUF1 archive: ASCII `"HUF1"` (legacy alias of
/// [`HUFF_MAGIC_V1`], kept so older callers keep compiling).
pub const HUFF_MAGIC: [u8; 4] = *b"HUF1";
/// Magic bytes identifying a HUF1 archive: ASCII `"HUF1"`.
pub const HUFF_MAGIC_V1: [u8; 4] = *b"HUF1";
/// Magic bytes identifying a HUF2 archive: ASCII `"HUF2"`.
pub const HUFF_MAGIC_V2: [u8; 4] = *b"HUF2";
/// Legacy alias of [`HUFF_FMT_HUF1`]: the HUF1 on-disk version byte.
pub const HUFF_VERSION: u8 = 1;
/// Container format 1: frequency-table header (48 + 9·N bytes).
pub const HUFF_FMT_HUF1: u8 = 1;
/// Container format 2: canonical code-length header (48 + 256, or 48 empty).
pub const HUFF_FMT_HUF2: u8 = 2;
/// Maximum canonical code length in HUF2 (the C `HUF2_MAX_CODE_BITS` cap:
/// the 64-bit reader's refill guarantees ≥57 bits available pre-EOF, so a
/// 56-bit code can always be compared against the accumulator top bits).
pub const HUF2_MAX_CODE_BITS: usize = 56;
/// Length of a SHA-256 digest in bytes.
pub const SHA256_LEN: usize = 32;
/// Number of possible byte symbols (0..=255).
pub const MAX_SYMBOLS: usize = 256;
/// Maximum Huffman tree nodes for a full 256-leaf tree (2·256 − 1).
pub const MAX_TREE_NODES: usize = 2 * MAX_SYMBOLS - 1;
/// Capacity of the engine registry (mirrors C's `MAX_ENGINES`).
pub const MAX_ENGINES: usize = 16;
/// Streaming I/O chunk size: 64 KiB (output bytes are chunk-independent).
pub const IO_BUFFER_SIZE: usize = 64 * 1024;
/// Maximum Huffman code length in bits (a 256-leaf tree is at most 255 deep).
pub const MAX_CODE_LEN: usize = 255;
/// Maximum accepted interactive-menu path length in bytes (as in C).
pub const MAX_PATH_LEN: usize = 4096;
/// Size of the fixed (non-table) part of the archive header:
/// 4 magic + 1 version + 1 padding + 2 count + 8 size + 32 sha256.
pub const FIXED_HDR_SIZE: usize = 48;
