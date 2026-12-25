//! Small custom error type shared by every huffzip module.
//!
//! The C version returns `bool` and prints one `Error: ...` line to stderr
//! from inside each helper. The Rust port instead propagates a typed
//! [`HuffError`] up to the three public verbs in [`crate::compress`], which
//! print exactly one clear `Error: ...` line before returning failure. This
//! keeps library code testable (no hidden stderr writes) while preserving
//! the C console contract at the CLI boundary.

use std::fmt;
use std::io;

/// Errors that can occur while compressing, decompressing, or verifying.
///
/// Variants are grouped by concern so callers (and tests) can match on the
/// failure class. `Io` wraps the standard [`std::io::Error`]; the remaining
/// variants carry human-readable messages that mirror the C diagnostics.
#[derive(Debug)]
pub enum HuffError {
    /// An underlying I/O failure (open, read, write, close, seek, …).
    Io(io::Error),
    /// A message-only failure with an already formatted diagnostic.
    /// Used for the many strict-validation rejections in `header.rs` and
    /// `bitstream.rs`, mirroring the C `Error: ...` strings.
    Message(String),
    /// The restored file's SHA-256 does not match the archive header digest.
    /// This is reported by the verbs as `FAILED` (exit 1) and is distinct
    /// from a plain I/O error so callers can tell corruption from failure.
    HashMismatch,
}

/// Convenience alias for fallible huffzip operations.
pub type Result<T> = std::result::Result<T, HuffError>;

impl fmt::Display for HuffError {
    /// Formats the error for the single `Error: ...` line printed by verbs.
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            HuffError::Io(e) => write!(f, "{e}"),
            HuffError::Message(m) => write!(f, "{m}"),
            HuffError::HashMismatch => write!(f, "SHA-256 mismatch"),
        }
    }
}

impl std::error::Error for HuffError {
    /// Exposes the wrapped [`io::Error`] as the source when present.
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            HuffError::Io(e) => Some(e),
            HuffError::Message(_) | HuffError::HashMismatch => None,
        }
    }
}

impl From<io::Error> for HuffError {
    /// Lifts a standard I/O error into a [`HuffError::Io`] (used with `?`).
    fn from(e: io::Error) -> Self {
        HuffError::Io(e)
    }
}

/// Builds a [`HuffError::Message`] from a format string (mirrors the C
/// `fprintf(stderr, "Error: ...")` sites without printing here).
macro_rules! huff_err {
    ($($arg:tt)*) => {
        $crate::error::HuffError::Message(format!($($arg)*))
    };
}
pub(crate) use huff_err;
