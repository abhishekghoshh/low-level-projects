//! Pluggable codec-engine registry (`engine.c` in C).
//!
//! Each engine declares the container format it writes ([`HUFF_FMT_HUF1`]
//! or [`HUFF_FMT_HUF2`]) plus its `analyze`/`encode`/`decode` callbacks.
//! The shared driver in [`crate::compress`] owns the container pipeline;
//! an engine supplies only the hot paths. HUF1 engines (v1/v2) emit
//! byte-identical archives; v3 writes HUF2.
//!
//! Registration is compile-time gated by the Cargo features `v1`/`v2`/`v3`
//! (mirroring C's `-DENABLE_ENGINE_VN=0`): disabling a feature plugs the
//! engine out of [`builtin_engines`] entirely. The default engine is the
//! newest remaining registered one (v3 > v2 > v1), exactly as in C.

use std::io::{Read, Write};
use std::path::Path;

use crate::error::Result;
use crate::header::HuffHeader;
use crate::huffman::HuffmanNode;
use crate::{HUFF_FMT_HUF1, HUFF_FMT_HUF2, MAX_ENGINES, MAX_SYMBOLS, SHA256_LEN};

/// Pass 1 callback: stream `input` once, filling `freq`, the total byte
/// count, and the SHA-256 digest. (C: `analyze`.)
pub type AnalyzeFn = fn(&mut dyn Read) -> Result<([u64; MAX_SYMBOLS], u64, [u8; SHA256_LEN])>;

/// Pass 2 encode callback: stream the rewound input, emitting the payload
/// for `hdr` (tree `root`, valid for HUF1; HUF2 derives codes from
/// `hdr.code_lengths`). (C: `encode_stream`.)
pub type EncodeFn = fn(
    &mut dyn Read,
    &mut dyn Write,
    Option<&HuffmanNode>,
    &HuffHeader,
    &Path,
    &Path,
) -> Result<()>;

/// Pass 2 decode callback: stream the archive payload, restoring
/// `hdr.original_size` bytes (`root` valid for HUF1, `None` for HUF2).
/// (C: `decode_stream`.)
pub type DecodeFn = fn(
    &mut dyn Read,
    &mut dyn Write,
    Option<&HuffmanNode>,
    &HuffHeader,
    &Path,
    &Path,
) -> Result<()>;

/// A pluggable codec engine: hot paths + its container format.
///
/// The Rust analogue of C's `HuffEngine` struct (const fn pointers instead
/// of function pointers embedded in a struct literal — same behavior).
#[derive(Clone, Copy)]
pub struct HuffEngine {
    /// Short CLI/menu identifier, e.g. `"v1"`, `"v2"`, `"v3"`.
    pub name: &'static str,
    /// Shown by engine listings and the menu.
    pub description: &'static str,
    /// Container spoken: [`HUFF_FMT_HUF1`] or [`HUFF_FMT_HUF2`].
    pub format_version: u8,
    /// Pass 1: frequency histogram + size + SHA-256.
    pub analyze: AnalyzeFn,
    /// Pass 2: payload encoder.
    pub encode_stream: EncodeFn,
    /// Pass 2: payload decoder.
    pub decode_stream: DecodeFn,
}

impl HuffEngine {
    /// Whether the engine is complete (non-empty name, valid format, all
    /// callbacks present) — always true for the statics, kept for parity
    /// with C's `huff_register_engine` validation.
    fn is_valid(&self) -> bool {
        !self.name.is_empty()
            && (self.format_version == HUFF_FMT_HUF1 || self.format_version == HUFF_FMT_HUF2)
    }
}

/// Container format display name ("HUF1"/"HUF2"/"UNKNOWN"), mirroring
/// `huff_format_name` in C.
pub fn format_name(fmt: u8) -> &'static str {
    if fmt == HUFF_FMT_HUF1 {
        "HUF1"
    } else if fmt == HUFF_FMT_HUF2 {
        "HUF2"
    } else {
        "UNKNOWN"
    }
}

/// The compile-time registered builtin engines, in registration order
/// (v1, v2, v3 — only those whose Cargo feature is enabled). This is the
/// registry: features plug engines in/out, so no runtime registration
/// state exists (the Rust-idiomatic analogue of C's guarded lazy
/// registration, which is idempotent by construction here).
pub fn builtin_engines() -> Vec<&'static HuffEngine> {
    let mut engines = Vec::new();
    #[cfg(feature = "v1")]
    engines.push(&crate::engine_v1::ENGINE_V1);
    #[cfg(feature = "v2")]
    engines.push(&crate::engine_v2::ENGINE_V2);
    #[cfg(feature = "v3")]
    engines.push(&crate::engine_v3::ENGINE_V3);
    // Parity with C's register-time validation (reject invalid/duplicate/
    // over-capacity): filter invalid entries and cap at MAX_ENGINES.
    engines.retain(|e| e.is_valid());
    let mut seen: Vec<&str> = Vec::new();
    engines.retain(|e| {
        if seen.contains(&e.name) {
            false
        } else {
            seen.push(e.name);
            true
        }
    });
    engines.truncate(MAX_ENGINES);
    engines
}

/// Finds a registered engine by exact name (`huff_find_engine` in C).
/// Returns `None` for an unknown name (including engines plugged out
/// at compile time).
pub fn find_engine(name: &str) -> Option<&'static HuffEngine> {
    builtin_engines().into_iter().find(|e| e.name == name)
}

/// Newest (last-registered) engine supporting container `fmt`
/// (`huff_best_engine_for_format` in C) — used for auto-decompression.
pub fn best_engine_for_format(fmt: u8) -> Option<&'static HuffEngine> {
    builtin_engines()
        .into_iter()
        .rev()
        .find(|e| e.format_version == fmt)
}

/// Preferred default engine (newest registered; v3 > v2 > v1), mirroring
/// `huff_default_engine` in C. `None` only when every engine feature is
/// disabled.
pub fn default_engine() -> Option<&'static HuffEngine> {
    find_engine("v3")
        .or_else(|| find_engine("v2"))
        .or_else(|| builtin_engines().into_iter().last())
}

/// Number of currently registered engines (`huff_engine_count` in C).
pub fn engine_count() -> usize {
    builtin_engines().len()
}

/// Engine at registry index `i`, or `None` when out of range
/// (`huff_engine_at` in C).
pub fn engine_at(i: usize) -> Option<&'static HuffEngine> {
    builtin_engines().into_iter().nth(i)
}

/// Renders the engine listing exactly like C's `huff_print_engines`:
///
/// ```text
/// Available engines:
///   v1    [HUF1]          Baseline bit-by-bit codec with pointer-based tree decoder
///   v3    [HUF2] [active] Canonical Huffman (compact HUF2 header, 64-bit accum, treeless LUT decode)
/// ```
///
/// `active` is marked `[active]` (pointer/name match semantics: the
/// active engine is one of the registered statics, so comparing names
/// is equivalent to C's pointer comparison).
pub fn print_engines(active: Option<&HuffEngine>) -> String {
    let mut out = String::from("Available engines:\n");
    for e in builtin_engines() {
        let is_active = active.is_some_and(|a| a.name == e.name);
        out.push_str(&format!(
            "  {:<5} [{:<4}]{:<9} {}\n",
            e.name,
            format_name(e.format_version),
            if is_active { " [active]" } else { "" },
            e.description
        ));
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Checks registry contents, lookups, defaults, and best-for-format
    /// under the current feature set (the C `test_registry` checks,
    /// feature-gated the same way).
    #[test]
    fn registry_lookups_and_defaults() {
        let count = engine_count();
        assert!(count <= MAX_ENGINES);

        #[cfg(feature = "v1")]
        assert!(find_engine("v1").is_some(), "find v1");
        #[cfg(feature = "v2")]
        assert!(find_engine("v2").is_some(), "find v2");
        #[cfg(feature = "v3")]
        assert!(find_engine("v3").is_some(), "find v3");
        assert!(find_engine("nope").is_none(), "unknown engine -> None");
        assert!(find_engine("").is_none());

        #[cfg(feature = "v3")]
        assert_eq!(
            default_engine().map(|e| e.name),
            Some("v3"),
            "default prefers v3"
        );
        #[cfg(all(not(feature = "v3"), feature = "v2"))]
        assert_eq!(
            default_engine().map(|e| e.name),
            Some("v2"),
            "default prefers v2"
        );
        #[cfg(all(not(feature = "v3"), not(feature = "v2"), feature = "v1"))]
        assert_eq!(
            default_engine().map(|e| e.name),
            Some("v1"),
            "default falls back to v1"
        );

        assert!(engine_at(0).is_some() || count == 0);
        assert!(engine_at(9999).is_none(), "engine_at out of range -> None");

        // Listing shows name, format tag, active marker, description.
        let listing = print_engines(default_engine());
        assert!(listing.starts_with("Available engines:\n"));
        assert!(listing.contains("[HUF1]") || listing.contains("[HUF2]"));
        assert!(listing.contains("[active]"), "default engine marked active");
    }

    /// Checks best-engine-for-format picks the newest speaker of each
    /// container (v2 for HUF1 when registered, else v1; v3 for HUF2).
    #[test]
    fn best_for_format_picks_newest() {
        #[cfg(feature = "v2")]
        assert_eq!(
            best_engine_for_format(HUFF_FMT_HUF1).map(|e| e.name),
            Some("v2"),
            "newest HUF1 engine is v2"
        );
        #[cfg(all(not(feature = "v2"), feature = "v1"))]
        assert_eq!(
            best_engine_for_format(HUFF_FMT_HUF1).map(|e| e.name),
            Some("v1")
        );
        #[cfg(not(any(feature = "v1", feature = "v2")))]
        assert!(best_engine_for_format(HUFF_FMT_HUF1).is_none());

        #[cfg(feature = "v3")]
        assert_eq!(
            best_engine_for_format(HUFF_FMT_HUF2).map(|e| e.name),
            Some("v3")
        );
        #[cfg(not(feature = "v3"))]
        assert!(best_engine_for_format(HUFF_FMT_HUF2).is_none());

        assert!(best_engine_for_format(99).is_none());
        let _ = count_unused();
    }

    /// Keeps `engine_count` exercised even in minimal feature builds.
    fn count_unused() -> usize {
        engine_count()
    }
}
