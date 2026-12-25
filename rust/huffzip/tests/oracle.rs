//! Byte-compatibility oracle tests with precomputed `.huf` fixtures.
//!
//! The fixture bytes below were produced by the C huffzip binary
//! (`c/huffzip` reference build, `-e v1/v2/v3 compress`) for the
//! worked-example input `b"aaaaabbcd"` (a=5, b=2, c=1, d=1 — HUF1 codes
//! `a=1, b=00, c=010, d=011`; HUF2 canonical lengths a=1,b=2,c=3,d=3 ->
//! codes `a=0, b=10, c=110, d=111`). The tests assert the Rust
//! compressor emits exactly these bytes per engine (v1 == v2 == HUF1
//! fixture; v3 == HUF2 fixture) and that each fixture decompresses
//! back to the original input. Any drift in tree ordering, header
//! layout, canonical assignment, or bit packing fails here first.
//! Full-corpus live comparisons against the C binary are documented in
//! `docs/07-test-cases-and-verification.md`.

use std::fs;
use std::path::PathBuf;

use huffzip::compress::{compress_file_with_engine, decompress_file, decompress_file_ex};
use huffzip::engine::find_engine;
use huffzip::error::HuffError;

/// Worked-example plaintext: `a`x5, `b`x2, `c`x1, `d`x1 (9 bytes).
const PLAINTEXT: &[u8] = b"aaaaabbcd";

/// SHA-256 of [`PLAINTEXT`] (machine-verified with `python3 hashlib`).
const PLAINTEXT_SHA256_HEX: &str =
    "82dd9be7ae21647a16319ce3ad19714ed1c3c66d46e70fccf897fc1ac59d1f64";

/// The exact HUF1 `.huf` bytes the C binary produces for [`PLAINTEXT`]
/// with engines v1 and v2 (byte-identical): 48-byte fixed header
/// (padding 1, 4 symbols, size 9, digest), then the 4-entry frequency
/// table (a=5, b=2, c=1, d=1 ascending), then the 2-byte MSB-first
/// payload `11111000 00100110` = `0xF8, 0x26` (15 code bits + 1 zero pad
/// bit). Total: 48 + 36 + 2 = 86 bytes.
const FIXTURE_HUF1: &[u8] = &[
    // Fixed header: magic "HUF1"
    0x48, 0x55, 0x46, 0x31, // version = 1, padding_bits = 1
    0x01, 0x01, // symbol_count = 4 (LE u16)
    0x04, 0x00, // original_size = 9 (LE u64)
    0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // SHA-256 digest of "aaaaabbcd"
    0x82, 0xdd, 0x9b, 0xe7, 0xae, 0x21, 0x64, 0x7a, 0x16, 0x31, 0x9c, 0xe3, 0xad, 0x19, 0x71, 0x4e,
    0xd1, 0xc3, 0xc6, 0x6d, 0x46, 0xe7, 0x0f, 0xcc, 0xf8, 0x97, 0xfc, 0x1a, 0xc5, 0x9d, 0x1f, 0x64,
    // Freq table entry: 'a' (97) = 5
    0x61, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    // Freq table entry: 'b' (98) = 2
    0x62, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    // Freq table entry: 'c' (99) = 1
    0x63, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    // Freq table entry: 'd' (100) = 1
    0x64, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    // Payload: aaaaabbcd bits 111110000010011 + 1 zero pad -> 0xF8, 0x26
    0xF8, 0x26,
];

/// The exact HUF2 `.huf` bytes the C binary produces for [`PLAINTEXT`]
/// with engine v3: 48-byte fixed header (magic `"HUF2"`, version 2,
/// padding 1, 4 symbols, size 9, digest), then the dense
/// `code_lengths[256]` (a=1, b=2, c=3, d=3; everything else 0), then
/// the 2-byte canonical payload: a=0, b=10, c=110, d=111 ->
/// bits `000001010111011` + 1 zero pad = `0x05, 0x6E`. Total:
/// 48 + 256 + 2 = 306 bytes.
const FIXTURE_HUF2: &[u8] = &[
    0x48, 0x55, 0x46, 0x32, 0x02, 0x01, 0x04, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x82, 0xDD, 0x9B, 0xE7, 0xAE, 0x21, 0x64, 0x7A, 0x16, 0x31, 0x9C, 0xE3, 0xAD, 0x19, 0x71, 0x4E,
    0xD1, 0xC3, 0xC6, 0x6D, 0x46, 0xE7, 0x0F, 0xCC, 0xF8, 0x97, 0xFC, 0x1A, 0xC5, 0x9D, 0x1F, 0x64,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x02, 0x03, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x05, 0x6E,
];

/// Creates a fresh scratch directory under the system temp dir.
fn scratch_dir(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "huffzip-rs-oracle-{}-{tag}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    ));
    fs::create_dir_all(&dir).expect("create scratch dir");
    dir
}

/// Asserts engines v1 and v2 compress the worked example byte-identical
/// to the C HUF1 fixture, and that the fixture restores the plaintext
/// (auto and explicit-matching).
#[test]
fn huf1_worked_example_byte_identical_to_c() {
    // HUF1 fixtures need a HUF1-speaking engine registered in this build
    // (a v3-only plug-out build has none; the C tests gate the same way).
    if find_engine("v1").is_none() && find_engine("v2").is_none() {
        return;
    }
    // Sanity: the fixture hex digest equals the machine-verified constant.
    let digest_hex: String = FIXTURE_HUF1[16..48]
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    assert_eq!(digest_hex, PLAINTEXT_SHA256_HEX);
    assert_eq!(FIXTURE_HUF1.len(), 86);
    assert_eq!(FIXTURE_HUF2.len(), 306);

    let dir = scratch_dir("worked-huf1");
    let inp = dir.join("in.bin");
    fs::write(&inp, PLAINTEXT).unwrap();

    for name in ["v1", "v2"] {
        let Some(eng) = find_engine(name) else {
            continue;
        };
        let arc = dir.join(format!("out-{name}.huf"));
        compress_file_with_engine(eng, &inp, &arc).expect("compress worked example");
        let produced = fs::read(&arc).unwrap();
        assert_eq!(
            produced, FIXTURE_HUF1,
            "Rust {name} archive must be byte-identical to the C HUF1 fixture"
        );
    }

    // The C fixture itself must decompress here (auto-detection).
    let fixture_path = dir.join("fixture.huf");
    fs::write(&fixture_path, FIXTURE_HUF1).unwrap();
    let restored = dir.join("restored.bin");
    decompress_file(&fixture_path, &restored).expect("decompress C HUF1 fixture");
    assert_eq!(fs::read(&restored).unwrap(), PLAINTEXT);

    let _ = fs::remove_dir_all(&dir);
}

/// Asserts engine v3 compresses the worked example byte-identical to
/// the C HUF2 fixture, and that the fixture restores the plaintext.
#[test]
fn huf2_worked_example_byte_identical_to_c() {
    let Some(v3) = find_engine("v3") else { return };

    let dir = scratch_dir("worked-huf2");
    let inp = dir.join("in.bin");
    let arc = dir.join("out.huf");
    fs::write(&inp, PLAINTEXT).unwrap();

    compress_file_with_engine(v3, &inp, &arc).expect("compress worked example (v3)");
    let produced = fs::read(&arc).unwrap();
    assert_eq!(
        produced, FIXTURE_HUF2,
        "Rust v3 archive must be byte-identical to the C HUF2 fixture"
    );

    // The C fixture itself must decompress here (auto + explicit v3).
    let fixture_path = dir.join("fixture.huf2");
    fs::write(&fixture_path, FIXTURE_HUF2).unwrap();
    let restored = dir.join("restored.bin");
    decompress_file(&fixture_path, &restored).expect("auto-decompress C HUF2 fixture");
    assert_eq!(fs::read(&restored).unwrap(), PLAINTEXT);
    let restored2 = dir.join("restored2.bin");
    decompress_file_ex(Some(v3), true, &fixture_path, &restored2)
        .expect("explicit-v3 decompress C HUF2 fixture");
    assert_eq!(fs::read(&restored2).unwrap(), PLAINTEXT);

    let _ = fs::remove_dir_all(&dir);
}

/// Asserts a tampered HUF1 fixture (one payload byte flipped) is
/// rejected — the oracle's negative control. A mid-payload flip
/// decodes to wrong bytes, so the re-hash mismatches and the verb
/// returns [`HuffError::HashMismatch`]. Matching C, the wrongly
/// restored file is *kept* for inspection on a hash mismatch (only
/// decode/IO errors remove partial output), so this test asserts the
/// file remains with the garbled contents `bbdababaa`.
#[test]
fn tampered_fixture_rejected() {
    if find_engine("v1").is_none() && find_engine("v2").is_none() {
        return; // HUF1 fixture needs a HUF1 engine (see above)
    }
    let dir = scratch_dir("tampered");
    let bad = dir.join("bad.huf");
    let out = dir.join("out.bin");
    let mut tampered = FIXTURE_HUF1.to_vec();
    // Flip a real payload bit well before the padding (byte 84).
    tampered[84] ^= 0xFF;
    fs::write(&bad, &tampered).unwrap();

    let result = decompress_file(&bad, &out);
    assert!(
        matches!(result, Err(HuffError::HashMismatch)),
        "tampered fixture must fail the hash check, got {result:?}"
    );
    // Kept for inspection, with exactly the garbled bytes C produces.
    assert_eq!(fs::read(&out).unwrap(), b"bbdababaa".to_vec());
    let _ = fs::remove_dir_all(&dir);
}
