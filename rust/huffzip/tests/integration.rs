//! Integration tests for the huffzip library's public verbs.
//!
//! Drives `compress_file` / `compress_file_with_engine` /
//! `decompress_file` / `decompress_file_ex` /
//! `verify_decompressed_file` on real files in a unique temp
//! subdirectory: text, empty, single-symbol, and all-bytes round-trips
//! per engine, v1/v2 HUF1 byte-identity, HUF2 header savings, cross-
//! decode (HUF1 auto, HUF2 auto), explicit matching/mismatching `-e`,
//! deep-code/Fibonacci fixtures, and corrupt-archive rejection
//! (output removed). Mirrors the C `test_integration.c` suite and the
//! `tests/test_huffzip.sh` engine cases (7b/7c).

use std::fs;
use std::path::{Path, PathBuf};

use huffzip::compress::{
    compress_file, compress_file_with_engine, decompress_file, decompress_file_ex,
    verify_decompressed_file,
};
use huffzip::engine::find_engine;
use huffzip::error::HuffError;

/// Creates a fresh, uniquely-named scratch directory for one test.
fn scratch_dir(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "huffzip-rs-test-{}-{tag}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    ));
    fs::create_dir_all(&dir).expect("create scratch dir");
    dir
}

/// Best-effort removal of a scratch directory (and its contents).
fn cleanup(dir: &Path) {
    let _ = fs::remove_dir_all(dir);
}

/// Full round-trip with the default engine: compress -> decompress ->
/// verify, byte-compare.
fn round_trip(tag: &str, input: &[u8]) {
    let dir = scratch_dir(tag);
    let inp = dir.join("in.bin");
    let arc = dir.join("out.huf");
    let out = dir.join("out.bin");
    fs::write(&inp, input).unwrap();

    compress_file(&inp, &arc).expect("compress succeeds");
    decompress_file(&arc, &out).expect("decompress succeeds");
    assert_eq!(fs::read(&inp).unwrap(), fs::read(&out).unwrap());
    verify_decompressed_file(&arc, &out).expect("verify succeeds");
    cleanup(&dir);
}

/// Full round-trip with engine `name`: compress with that engine,
/// decompress with that engine (explicit, strict), verify.
fn round_trip_engine(tag: &str, engine: &str, input: &[u8]) {
    let dir = scratch_dir(tag);
    let eng = find_engine(engine).unwrap_or_else(|| panic!("engine {engine} registered"));
    let inp = dir.join("in.bin");
    let arc = dir.join("out.huf");
    let out = dir.join("out.bin");
    fs::write(&inp, input).unwrap();

    compress_file_with_engine(eng, &inp, &arc).expect("compress succeeds");
    decompress_file_ex(Some(eng), true, &arc, &out).expect("strict decompress succeeds");
    assert_eq!(fs::read(&inp).unwrap(), fs::read(&out).unwrap());
    verify_decompressed_file(&arc, &out).expect("verify succeeds");
    cleanup(&dir);
}

/// Text round-trip (high redundancy), default engine.
#[test]
fn round_trip_text() {
    round_trip(
        "text",
        b"Huffman coding assigns shorter bit codes to frequent symbols.\n\
          Huffman coding assigns shorter bit codes to frequent symbols.\n",
    );
}

/// Empty-file round-trip (metadata-only archive), default engine.
#[test]
fn round_trip_empty() {
    round_trip("empty", b"");
}

/// Single-symbol round-trip (1000 x 'A', 1-bit code), default engine.
#[test]
fn round_trip_single_symbol() {
    round_trip("single", &vec![b'A'; 1000]);
}

/// All-256-byte-values binary round-trip, default engine.
#[test]
fn round_trip_all_bytes() {
    let data: Vec<u8> = (0u32..256).map(|b| b as u8).collect();
    round_trip("allbytes", &data);
}

/// One-byte round-trip, default engine.
#[test]
fn round_trip_one_byte() {
    round_trip("one", b"Z");
}

/// Every registered engine round-trips text/empty/single/all-bytes
/// (engine-gated: engines plugged out at compile time are skipped).
#[test]
fn per_engine_round_trips() {
    let text_owned = b"Huffman coding assigns shorter bit codes to frequent symbols. ".repeat(4);
    let text: &[u8] = &text_owned;
    let all: Vec<u8> = (0u32..256).map(|b| b as u8).collect();
    for name in ["v1", "v2", "v3"] {
        if find_engine(name).is_none() {
            continue;
        }
        round_trip_engine(&format!("eng-{name}-text"), name, text);
        round_trip_engine(&format!("eng-{name}-empty"), name, b"");
        round_trip_engine(&format!("eng-{name}-single"), name, &vec![b'A'; 1000]);
        round_trip_engine(&format!("eng-{name}-all"), name, &all);
    }
}

/// v1 and v2 archives are byte-identical HUF1 (C test 7b), and each
/// engine cross-decodes the other's archive (explicit matching `-e`).
#[test]
fn v1_v2_byte_identical_and_cross_decode() {
    let (v1, v2) = match (find_engine("v1"), find_engine("v2")) {
        (Some(a), Some(b)) => (a, b),
        _ => return, // engine(s) plugged out in this build
    };
    let dir = scratch_dir("v1v2");
    let inp = dir.join("small.txt");
    let a1 = dir.join("small_v1.huf");
    let a2 = dir.join("small_v2.huf");
    let o1 = dir.join("cross_v1.out");
    let o2 = dir.join("cross_v2.out");
    let data = b"Huffman coding assigns shorter bit codes to frequent symbols.\n".repeat(50);
    fs::write(&inp, &data).unwrap();

    compress_file_with_engine(v1, &inp, &a1).unwrap();
    compress_file_with_engine(v2, &inp, &a2).unwrap();
    assert_eq!(
        fs::read(&a1).unwrap(),
        fs::read(&a2).unwrap(),
        "v1/v2 HUF1 archives byte-identical"
    );
    let bytes = fs::read(&a1).unwrap();
    assert_eq!(&bytes[0..4], b"HUF1");

    decompress_file_ex(Some(v2), true, &a1, &o2).unwrap();
    decompress_file_ex(Some(v1), true, &a2, &o1).unwrap();
    assert_eq!(fs::read(&o1).unwrap(), data);
    assert_eq!(fs::read(&o2).unwrap(), data);
    cleanup(&dir);
}

/// HUF2 (v3) header is smaller than HUF1 on full-alphabet input:
/// 304 bytes vs 48 + 9·256 = 2352 bytes (payload identical), and the
/// archive auto-decompresses. (Payload equality is asserted via the
/// total sizes: same code lengths => same payload length.)
#[test]
fn v3_huf2_smaller_header_full_alphabet() {
    let (v1, v3) = match (find_engine("v1"), find_engine("v3")) {
        (Some(a), Some(b)) => (a, b),
        _ => return,
    };
    let dir = scratch_dir("huf2size");
    let inp = dir.join("all.bin");
    let a1 = dir.join("all_v1.huf");
    let a3 = dir.join("all_v3.huf");
    let out = dir.join("all.out");
    let data: Vec<u8> = (0u32..256).flat_map(|b| [b as u8; 40]).collect();
    fs::write(&inp, &data).unwrap();

    compress_file_with_engine(v1, &inp, &a1).unwrap();
    compress_file_with_engine(v3, &inp, &a3).unwrap();
    let b1 = fs::read(&a1).unwrap();
    let b3 = fs::read(&a3).unwrap();
    assert_eq!(&b3[0..4], b"HUF2", "v3 writes HUF2");
    assert_eq!(&b1[0..4], b"HUF1");
    // Header sizes: HUF1 2352, HUF2 304; payloads equal => totals differ
    // by exactly the header delta.
    assert_eq!(
        b1.len() - b3.len(),
        2352 - 304,
        "HUF2 header saves 2048 bytes"
    );

    // Auto-decompress detects HUF2 without any -e selection.
    decompress_file(&a3, &out).unwrap();
    assert_eq!(fs::read(&out).unwrap(), data);
    cleanup(&dir);
}

/// Cross-decode: HUF1 auto (no -e) and HUF2 auto both restore, and
/// explicit matching -e decompress works for both formats.
#[test]
fn cross_decode_auto_and_explicit() {
    let dir = scratch_dir("crossdec");
    let inp = dir.join("in.txt");
    let data = b"cross decode checks for both container formats\n".repeat(20);
    fs::write(&inp, &data).unwrap();

    for name in ["v1", "v2", "v3"] {
        let Some(eng) = find_engine(name) else {
            continue;
        };
        let arc = dir.join(format!("{name}.huf"));
        compress_file_with_engine(eng, &inp, &arc).unwrap();

        // Auto (no explicit engine) must detect the format by itself.
        let auto_out = dir.join(format!("{name}.auto.out"));
        decompress_file(&arc, &auto_out).unwrap();
        assert_eq!(fs::read(&auto_out).unwrap(), data, "{name} auto-decode");

        // Explicit matching engine (strict) must succeed.
        let exp_out = dir.join(format!("{name}.exp.out"));
        decompress_file_ex(Some(eng), true, &arc, &exp_out).unwrap();
        assert_eq!(fs::read(&exp_out).unwrap(), data, "{name} explicit decode");

        verify_decompressed_file(&arc, &auto_out).unwrap();
    }
    cleanup(&dir);
}

/// An explicit `-e` engine whose format mismatches the archive fails
/// cleanly with guidance, nonzero result, and NO partial output
/// (v1/v2 → HUF2 archive; v3 → HUF1 archive). Auto mode (non-strict)
/// instead picks the compatible engine.
#[test]
fn mismatched_engine_rejected_no_output() {
    let dir = scratch_dir("mismatch");
    let inp = dir.join("in.txt");
    fs::write(
        &inp,
        b"mismatch checks must leave no partial output\n".repeat(10),
    )
    .unwrap();

    let cases: &[(&str, &str)] = &[("v1", "v3"), ("v2", "v3"), ("v3", "v1"), ("v3", "v2")];
    for (enc, dec) in cases {
        let (Some(enc_eng), Some(dec_eng)) = (find_engine(enc), find_engine(dec)) else {
            continue;
        };
        let arc = dir.join(format!("enc-{enc}.huf"));
        let out = dir.join(format!("dec-{dec}.out"));
        compress_file_with_engine(enc_eng, &inp, &arc).unwrap();
        let result = decompress_file_ex(Some(dec_eng), true, &arc, &out);
        assert!(
            result.is_err(),
            "{enc} archive + {dec} engine must be rejected"
        );
        assert!(
            !out.exists(),
            "no partial output for mismatched {dec} on {enc}"
        );

        // Non-strict (menu-style) auto-switch succeeds instead.
        let auto_out = dir.join(format!("auto-{dec}.out"));
        decompress_file_ex(Some(dec_eng), false, &arc, &auto_out).unwrap();
        assert!(auto_out.exists());
    }
    // No registered engine for a format: simulate by requesting auto on
    // an archive whose format no *other* engine speaks is covered by
    // best_engine_for_format unit tests; here assert strict rejection
    // message path leaves nothing behind (checked above per case).
    cleanup(&dir);
}

/// Deep-code fixture: Fibonacci frequencies force >12-bit codes
/// (v2 LUT fallback / v3 canonical slow path) and, scaled up, >64-bit
/// HUF1 codes (v2 slow-table fallback). v1/v2 archives stay identical
/// and both cross-decode; v3 (capped at 56 bits) round-trips via auto.
#[test]
fn deep_code_fibonacci_fixture() {
    // C test 7c shape: fib counts scaled by /1000 (min 1).
    let mut fib = vec![1u64, 1];
    while fib.len() < 40 {
        let n = fib[fib.len() - 1] + fib[fib.len() - 2];
        fib.push(n);
    }
    let mut data: Vec<u8> = Vec::new();
    for (i, &f) in fib.iter().enumerate() {
        let count = (f / 1000).max(1) as usize;
        data.extend(std::iter::repeat_n(65u8 + i as u8, count));
    }

    let dir = scratch_dir("deep");
    let inp = dir.join("deep.bin");
    fs::write(&inp, &data).unwrap();

    if let (Some(v1), Some(v2)) = (find_engine("v1"), find_engine("v2")) {
        let a1 = dir.join("deep_v1.huf");
        let a2 = dir.join("deep_v2.huf");
        let o1 = dir.join("deep_out1.bin");
        let o2 = dir.join("deep_out2.bin");
        compress_file_with_engine(v1, &inp, &a1).unwrap();
        compress_file_with_engine(v2, &inp, &a2).unwrap();
        assert_eq!(
            fs::read(&a1).unwrap(),
            fs::read(&a2).unwrap(),
            "deep v1==v2"
        );
        decompress_file_ex(Some(v2), true, &a1, &o2).unwrap();
        decompress_file_ex(Some(v1), true, &a2, &o1).unwrap();
        assert_eq!(fs::read(&o1).unwrap(), data);
        assert_eq!(fs::read(&o2).unwrap(), data);
    }

    if let Some(v3) = find_engine("v3") {
        let a3 = dir.join("deep_v3.huf");
        let o3 = dir.join("deep_out3.bin");
        compress_file_with_engine(v3, &inp, &a3).unwrap();
        // HUF2 caps at 56 bits: header-valid, auto-decodes.
        let bytes = fs::read(&a3).unwrap();
        assert_eq!(&bytes[0..4], b"HUF2");
        decompress_file(&a3, &o3).unwrap();
        assert_eq!(fs::read(&o3).unwrap(), data);
    }
    cleanup(&dir);
}

/// Same input/output path must be rejected — and the file must survive.
#[test]
fn same_path_rejected_and_file_kept() {
    let dir = scratch_dir("samepath");
    let f = dir.join("same.bin");
    fs::write(&f, b"data").unwrap();
    assert!(
        compress_file(&f, &f).is_err(),
        "compress same-path rejected"
    );
    assert!(
        decompress_file(&f, &f).is_err(),
        "decompress same-path rejected"
    );
    assert_eq!(fs::read(&f).unwrap(), b"data");
    cleanup(&dir);
}

/// Corrupted archive: flip a mid-payload byte; decompress must fail and
/// must not leave the partial output behind (both formats).
#[test]
fn corrupt_archive_rejected_no_output() {
    let dir = scratch_dir("corrupt");
    let inp = dir.join("note.txt");
    fs::write(
        &inp,
        b"Huffman coding assigns shorter bit codes to frequent symbols. ".repeat(4),
    )
    .unwrap();

    for name in ["v1", "v3"] {
        let Some(eng) = find_engine(name) else {
            continue;
        };
        let arc = dir.join(format!("small-{name}.huf"));
        let corrupt = dir.join(format!("corrupt-{name}.huf"));
        let bad_out = dir.join(format!("bad-{name}.out"));
        compress_file_with_engine(eng, &inp, &arc).unwrap();

        let mut data = fs::read(&arc).unwrap();
        let mid = data.len() / 2;
        data[mid] ^= 0xFF;
        fs::write(&corrupt, &data).unwrap();

        assert!(
            decompress_file(&corrupt, &bad_out).is_err(),
            "{name} corrupt rejected"
        );
        assert!(
            !bad_out.exists(),
            "no output left for corrupt {name} archive"
        );
    }
    cleanup(&dir);
}

/// Truncated archive: decompress must fail cleanly (no panic, no output),
/// for both formats (fixed header, table, and payload truncations).
#[test]
fn truncated_archive_rejected() {
    let dir = scratch_dir("trunc");
    let inp = dir.join("in.txt");
    fs::write(&inp, b"hello huffman hello hello!!\n").unwrap();

    for name in ["v1", "v3"] {
        let Some(eng) = find_engine(name) else {
            continue;
        };
        let arc = dir.join(format!("a-{name}.huf"));
        compress_file_with_engine(eng, &inp, &arc).unwrap();
        let data = fs::read(&arc).unwrap();
        for cut in [10usize, 47, 60, 100] {
            if cut >= data.len() {
                continue;
            }
            let trunc = dir.join(format!("trunc-{name}-{cut}.huf"));
            let out = dir.join(format!("out-{name}-{cut}.bin"));
            fs::write(&trunc, &data[..cut]).unwrap();
            assert!(
                decompress_file(&trunc, &out).is_err(),
                "{name} truncated at {cut} rejected"
            );
            assert!(!out.exists(), "{name} truncated at {cut}: no output");
        }
    }
    cleanup(&dir);
}

/// Tampered restored file: verify must fail with `HashMismatch`
/// (both formats).
#[test]
fn tampered_file_verify_fails() {
    let dir = scratch_dir("tamper");
    let inp = dir.join("in.txt");
    fs::write(&inp, b"some content worth protecting\n".repeat(10)).unwrap();

    for name in ["v1", "v3"] {
        let Some(eng) = find_engine(name) else {
            continue;
        };
        let arc = dir.join(format!("a-{name}.huf"));
        let restored = dir.join(format!("restored-{name}.txt"));
        compress_file_with_engine(eng, &inp, &arc).unwrap();
        decompress_file(&arc, &restored).unwrap();
        let mut tampered = fs::read(&restored).unwrap();
        tampered.push(b'!');
        fs::write(&restored, &tampered).unwrap();

        match verify_decompressed_file(&arc, &restored) {
            Err(HuffError::HashMismatch) => {}
            other => panic!("expected HashMismatch for {name}, got {other:?}"),
        }
    }
    cleanup(&dir);
}

/// Missing input files must fail cleanly (no panic, no output created).
#[test]
fn missing_input_fails_cleanly() {
    let dir = scratch_dir("missing");
    let missing = dir.join("nope.bin");
    let arc = dir.join("out.huf");
    assert!(compress_file(&missing, &arc).is_err());
    assert!(!arc.exists());
    assert!(decompress_file(&missing, &dir.join("out.bin")).is_err());
    assert!(verify_decompressed_file(&missing, &dir.join("out.bin")).is_err());
    cleanup(&dir);
}
