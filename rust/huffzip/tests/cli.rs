//! CLI behaviour tests: drive the compiled binary via `std::process`.
//!
//! Covers exit codes (0 success / 1 any failure / 1 bad usage),
//! order-independent `-e`/`--engine`/`--engine=NAME` flags,
//! `--list-engines` and the `engines` subcommand, `-h`/`--help`, the
//! interactive menu (options 1–5 incl. live engine switching via
//! option 4, and EOF exit), explicit matching/mismatching `-e`
//! decompression, and full menu/CLI round-trips. Mirrors the C
//! `main.c` dispatch contract.

use std::fs;
use std::io::Write;
use std::path::PathBuf;
use std::process::{Command, Stdio};

/// Creates a fresh scratch directory under the system temp dir.
fn scratch_dir(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "huffzip-rs-cli-{}-{tag}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    ));
    fs::create_dir_all(&dir).expect("create scratch dir");
    dir
}

/// Runs the huffzip binary with `args`, optionally feeding `stdin_text`.
/// Returns `(exit_code, stdout, stderr)`.
fn run(args: &[&str], stdin_text: Option<&str>) -> (i32, String, String) {
    let mut cmd = Command::new(env!("CARGO_BIN_EXE_huffzip"));
    cmd.args(args)
        .stdin(if stdin_text.is_some() {
            Stdio::piped()
        } else {
            Stdio::null()
        })
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    let mut child = cmd.spawn().expect("spawn huffzip");
    if let Some(text) = stdin_text {
        child
            .stdin
            .as_mut()
            .unwrap()
            .write_all(text.as_bytes())
            .unwrap();
    }
    let out = child.wait_with_output().expect("wait for huffzip");
    (
        out.status.code().unwrap_or(-1),
        String::from_utf8_lossy(&out.stdout).into_owned(),
        String::from_utf8_lossy(&out.stderr).into_owned(),
    )
}

/// Bad usage prints usage to stderr and exits 1.
#[test]
fn bad_usage_exits_1_with_usage() {
    let (code, _, stderr) = run(&["bogus"], None);
    assert_eq!(code, 1);
    assert!(stderr.contains("Usage:"));
    let (code, _, _) = run(&["compress", "only-one"], None);
    assert_eq!(code, 1);
    let (code, _, _) = run(&["menu", "extra"], None);
    assert_eq!(code, 1);
    let (code, _, _) = run(&["a", "b", "c", "d", "e"], None);
    assert_eq!(code, 1, "too many arguments rejected");
}

/// `-h`/`--help` show usage (with formats/default) and exit 0.
#[test]
fn help_exits_0_with_usage() {
    for flag in ["-h", "--help"] {
        let (code, _, stderr) = run(&[flag], None);
        assert_eq!(code, 0, "{flag} exits 0");
        assert!(stderr.contains("Usage:"), "{flag} shows usage");
        assert!(
            stderr.contains("Default compress engine:"),
            "{flag} shows default"
        );
        assert!(
            stderr.contains("Available engines:"),
            "{flag} lists engines"
        );
    }
}

/// `--list-engines` and the `engines` subcommand list engines
/// (name, format tag, active marker, description) and exit 0.
#[test]
fn list_engines_both_forms() {
    for args in [&["--list-engines"][..], &["engines"][..]] {
        let (code, stdout, _) = run(args, None);
        assert_eq!(code, 0);
        assert!(
            stdout.contains("Available engines:"),
            "listing header: {stdout}"
        );
        assert!(stdout.contains("[active]"), "active marker present");
        assert!(stdout.contains("[HUF"), "format tag present");
    }
    // Unknown engine names fail with guidance + listing, exit 1.
    let (code, _, stderr) = run(&["-e", "nope", "compress", "a", "b"], None);
    assert_eq!(code, 1);
    assert!(stderr.contains("Unknown engine 'nope'"));
    assert!(stderr.contains("Available engines:"));
    let (code, _, stderr) = run(&["--engine"], None);
    assert_eq!(code, 1);
    assert!(stderr.contains("Missing engine name"));
}

/// Menu exits 0 on option 5 and on EOF; invalid options re-prompt.
#[test]
fn menu_exit_paths() {
    let (code, stdout, _) = run(&[], Some("5\n"));
    assert_eq!(code, 0);
    assert!(stdout.contains("Select option"));

    let (code, stdout, _) = run(&[], Some(""));
    assert_eq!(code, 0);
    assert!(stdout.contains("EOF received. Exiting."));

    let (code, _, stderr) = run(&["menu"], Some("9\n5\n"));
    assert_eq!(code, 0);
    assert!(stderr.contains("Invalid option '9'"));
    assert!(stderr.contains("Enter 1, 2, 3, 4, or 5"));
}

/// Menu option 4 switches engines live: switch to v1, compress with it
/// (HUF1 archive), exit; then switch back to v3 in a second session and
/// confirm decompress auto-detects the HUF1 archive anyway.
#[test]
fn menu_engine_switch_live() {
    // Needs both engines in the binary (feature-gated like the C tests).
    if !cfg!(feature = "v1") || !cfg!(feature = "v3") {
        return; // engine(s) plugged out in this build
    }
    let dir = scratch_dir("menueswitch");
    let inp = dir.join("note.txt");
    let arc = dir.join("menu.huf");
    let out = dir.join("note.out.txt");
    fs::write(
        &inp,
        b"menu engine switching round trip with huffman coding\n",
    )
    .unwrap();

    // Session 1: pick v1 via option 4, compress, exit.
    let script = format!("4\nv1\n1\n{}\n{}\n5\n", inp.display(), arc.display());
    let (code, stdout, _) = run(&[], Some(&script));
    assert_eq!(code, 0);
    assert!(
        stdout.contains("Switched active engine to 'v1'"),
        "switch reported: {stdout}"
    );
    let bytes = fs::read(&arc).unwrap();
    assert_eq!(
        &bytes[0..4],
        b"HUF1",
        "menu compress wrote current engine's HUF1"
    );

    // Unknown engine in the menu is rejected without changing state.
    let (code, _, stderr) = run(&[], Some("4\nnope\n5\n"));
    assert_eq!(code, 0);
    assert!(stderr.contains("Unknown engine 'nope'"));

    // Session 2 (default v3 active): menu decompress auto-detects HUF1.
    let script2 = format!("2\n{}\n{}\n5\n", arc.display(), out.display());
    let (code, stdout, _) = run(&[], Some(&script2));
    assert_eq!(code, 0);
    assert!(stdout.contains("Engine / Format : v1 [HUF1]") || stdout.contains("PASSED"));
    assert_eq!(fs::read(&inp).unwrap(), fs::read(&out).unwrap());

    let _ = fs::remove_dir_all(&dir);
}

/// Full CLI + menu round-trip through the binary.
#[test]
fn cli_round_trip_and_menu_cycle() {
    let dir = scratch_dir("cycle");
    let inp = dir.join("note.txt");
    let arc = dir.join("note.huf");
    let out = dir.join("note.out.txt");
    fs::write(&inp, b"menu-driven round trip with huffman coding\n").unwrap();

    // CLI verbs (default engine).
    let (code, stdout, _) = run(
        &["compress", inp.to_str().unwrap(), arc.to_str().unwrap()],
        None,
    );
    assert_eq!(code, 0);
    assert!(
        stdout.contains("Engine / Format"),
        "compress reports engine: {stdout}"
    );
    let (code, stdout, _) = run(
        &["decompress", arc.to_str().unwrap(), out.to_str().unwrap()],
        None,
    );
    assert_eq!(code, 0);
    assert!(stdout.contains("PASSED"));
    assert_eq!(fs::read(&inp).unwrap(), fs::read(&out).unwrap());
    let (code, _, _) = run(
        &["verify", arc.to_str().unwrap(), out.to_str().unwrap()],
        None,
    );
    assert_eq!(code, 0);

    // Same-path guard via CLI exits 1 and keeps the file.
    let (code, _, stderr) = run(
        &["compress", inp.to_str().unwrap(), inp.to_str().unwrap()],
        None,
    );
    assert_eq!(code, 1);
    assert!(stderr.contains("must be different"));
    assert!(inp.exists());

    // Missing input exits 1 with an Error line and no output file.
    let missing_arc = dir.join("missing.huf");
    let (code, _, stderr) = run(
        &[
            "compress",
            dir.join("nope.bin").to_str().unwrap(),
            missing_arc.to_str().unwrap(),
        ],
        None,
    );
    assert_eq!(code, 1);
    assert!(stderr.contains("Error:"));
    assert!(!missing_arc.exists());

    // Menu-driven compress -> decompress -> exit.
    let menu_arc = dir.join("menu.huf");
    let menu_out = dir.join("menu.out.txt");
    let script = format!(
        "1\n{}\n{}\n2\n{}\n{}\n5\n",
        inp.display(),
        menu_arc.display(),
        menu_arc.display(),
        menu_out.display()
    );
    let (code, _, _) = run(&[], Some(&script));
    assert_eq!(code, 0);
    assert_eq!(fs::read(&inp).unwrap(), fs::read(&menu_out).unwrap());

    let _ = fs::remove_dir_all(&dir);
}

/// Order-independent `-e` flags (before/after the subcommand, `=` form),
/// v1/v2 byte-identity via the CLI, explicit matching `-e` decompress,
/// explicit mismatched `-e` decompress rejected with no partial output,
/// and auto-decompress in both directions.
#[test]
fn engine_flags_order_and_mismatch() {
    if !cfg!(feature = "v1") || !cfg!(feature = "v2") || !cfg!(feature = "v3") {
        return; // needs all three engines registered in this build
    }
    let dir = scratch_dir("engflags");
    let inp = dir.join("note.txt");
    fs::write(
        &inp,
        b"engine flag order and mismatch checks with huffman\n".repeat(20),
    )
    .unwrap();

    // -e before subcommand (v1) and --engine= after (v2): identical HUF1.
    let a1 = dir.join("v1.huf");
    let a2 = dir.join("v2.huf");
    let (code, _, _) = run(
        &[
            "-e",
            "v1",
            "compress",
            inp.to_str().unwrap(),
            a1.to_str().unwrap(),
        ],
        None,
    );
    assert_eq!(code, 0);
    let (code, _, _) = run(
        &[
            "compress",
            inp.to_str().unwrap(),
            a2.to_str().unwrap(),
            "--engine=v2",
        ],
        None,
    );
    assert_eq!(code, 0);
    let b1 = fs::read(&a1).unwrap();
    let b2 = fs::read(&a2).unwrap();
    assert_eq!(b1, b2, "v1/v2 CLI archives byte-identical");
    assert_eq!(&b1[0..4], b"HUF1");

    // --engine <name> separated form after the subcommand (v3 -> HUF2).
    let a3 = dir.join("v3.huf");
    let (code, stdout, _) = run(
        &[
            "compress",
            inp.to_str().unwrap(),
            a3.to_str().unwrap(),
            "--engine",
            "v3",
        ],
        None,
    );
    assert_eq!(code, 0);
    assert!(
        stdout.contains("v3 [HUF2]"),
        "v3 compress reports HUF2: {stdout}"
    );
    let b3 = fs::read(&a3).unwrap();
    assert_eq!(&b3[0..4], b"HUF2");

    // Explicit matching decompress (both formats, both orders).
    let cases: [(&PathBuf, &[&str]); 3] = [
        (&a1, &["-e", "v2", "decompress"]),
        (&a2, &["decompress"]),
        (&a3, &["--engine=v3", "decompress"]),
    ];
    for (idx, (arc, prefix)) in cases.iter().enumerate() {
        let out = dir.join(format!("exp{idx}.out"));
        let mut args: Vec<&str> = prefix.to_vec();
        args.push(arc.to_str().unwrap());
        args.push(out.to_str().unwrap());
        let (code, _, stderr) = run(&args, None);
        assert_eq!(
            code, 0,
            "explicit matching decompress case {idx} ({prefix:?}): {stderr}"
        );
        assert_eq!(fs::read(&out).unwrap(), fs::read(&inp).unwrap());
    }

    // Explicit mismatched decompress: v3 engine on HUF1 archive, and
    // v1 engine on HUF2 archive — rejected, no partial output.
    for (dec, arc) in [("v3", &a1), ("v3", &a2), ("v1", &a3), ("v2", &a3)] {
        let out = dir.join(format!(
            "bad-{dec}-{}.out",
            arc.file_name().unwrap().to_string_lossy()
        ));
        let (code, _, stderr) = run(
            &[
                "-e",
                dec,
                "decompress",
                arc.to_str().unwrap(),
                out.to_str().unwrap(),
            ],
            None,
        );
        assert_eq!(code, 1, "mismatched {dec} on {} rejected", arc.display());
        assert!(
            stderr.contains("auto-detection"),
            "guidance printed: {stderr}"
        );
        assert!(!out.exists(), "no partial output for mismatched {dec}");
    }

    // Auto-decompress (no -e) handles both formats.
    for (idx, arc) in [(&a1), (&a3)].iter().enumerate() {
        let out = dir.join(format!("auto{idx}.out"));
        let (code, _, _) = run(
            &["decompress", arc.to_str().unwrap(), out.to_str().unwrap()],
            None,
        );
        assert_eq!(code, 0, "auto-decompress case {idx}");
        assert_eq!(fs::read(&out).unwrap(), fs::read(&inp).unwrap());
    }

    let _ = fs::remove_dir_all(&dir);
}
