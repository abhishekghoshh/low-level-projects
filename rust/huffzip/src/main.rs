//! huffzip — interactive menu & command-line interface (thin wiring only).
//!
//! All behaviour lives in the library modules (`compress`, `engine`,
//! `header`, `bitstream`, `huffman`, `sha256`, `util`); this file owns
//! only argument parsing, menu prompting, and exit-code mapping,
//! mirroring C's `main.c`.
//!
//! Usage (engine flags `-e`/`--engine`/`--engine=NAME` are
//! order-independent — before or after the subcommand; `--` ends flag
//! parsing):
//! - (no args) or `menu` — interactive menu with the selected/default engine
//! - `compress <in> <out.huf>` / `decompress <in.huf> <out>` /
//!   `verify <in.huf> <restored>` — one-shot CLI verbs
//! - `engines` / `--list-engines` — list registered engines
//! - `-h` / `--help` — usage to stderr, exit 0
//! - anything else — usage text to stderr, exit 1

use std::io::{self, BufRead, Write};
use std::path::Path;
use std::process::ExitCode;

use huffzip::MAX_PATH_LEN;
use huffzip::compress::{compress_file_with_engine, decompress_file_ex, verify_decompressed_file};
use huffzip::engine::{HuffEngine, default_engine, find_engine, format_name, print_engines};

/// Reads one line from `stdin`, stripping trailing LF/CR.
///
/// Returns `None` on EOF before any input (the menu exits cleanly then).
/// Over-long lines are consumed and discarded so the next prompt starts
/// clean — the Rust analogue of C's bounded `read_line_trimmed` (which
/// also caps accepted paths at [`MAX_PATH_LEN`] bytes). An empty-but-present
/// line (just `\n`) yields `Some("")`, which the menu treats as an empty
/// path error, exactly as C does.
fn read_line_trimmed(stdin: &mut impl BufRead) -> Option<String> {
    let mut line = String::new();
    match stdin.read_line(&mut line) {
        Ok(0) => None, // EOF before any input
        Ok(_) => {
            // Strip trailing LF and optional CR (CRLF files piped in).
            if line.ends_with('\n') {
                line.pop();
                if line.ends_with('\r') {
                    line.pop();
                }
            }
            // Bound the accepted length like C's fixed buffers: anything
            // beyond MAX_PATH_LEN is truncated for path purposes.
            if line.len() > MAX_PATH_LEN {
                line.truncate(MAX_PATH_LEN);
            }
            Some(line)
        }
        Err(_) => None,
    }
}

/// Prints the usage forms to stderr (mirrors C `print_usage`, including
/// the default-engine line and the engine listing).
fn print_usage(prog: &str, def_eng: Option<&HuffEngine>) {
    let (name, fmt) = match def_eng {
        Some(e) => (e.name, format_name(e.format_version)),
        None => ("none", "none"),
    };
    eprint!(
        "Usage:\n  {prog} [-e|--engine <ver>]                                (Launch interactive menu)\n  {prog} [-e|--engine <ver>] compress   <input> <out.huf>   (Compress with SHA-256)\n  {prog} [-e|--engine <ver>] decompress <in.huf> <output>   (Decompress; auto-detects HUF1/HUF2)\n  {prog} verify <in.huf> <restored>                         (Verify HUF1 or HUF2 archive)\n  {prog} engines | --list-engines                           (List registered engines)\n\nDefault compress engine: {name} [{fmt}]\n"
    );
    eprint!("{}", print_engines(def_eng));
}

/// Runs the interactive menu loop starting with `engine` active.
///
/// Option 4 lists registered engines and switches the active one live
/// (unknown/empty names are rejected without changing state). Menu
/// compress writes the current engine's format; menu decompress
/// auto-detects the archive format (auto-switching the decoder);
/// operation failures never terminate the loop. Returns success on
/// normal exit (option 5 or EOF).
fn run_interactive_menu(mut engine: &HuffEngine) -> ExitCode {
    let stdin = io::stdin();
    let mut lock = stdin.lock();
    loop {
        println!(
            "\n=== Huffman Compressor & SHA-256 Verifier (Engine: {} [{}]) ===",
            engine.name,
            format_name(engine.format_version)
        );
        println!(
            "  1. Compress a file (writes {} via {})",
            format_name(engine.format_version),
            engine.name
        );
        println!("  2. Decompress a file (auto-detects HUF1/HUF2 + SHA-256 check)");
        println!("  3. Verify a decompressed file against a HUF1/HUF2 archive");
        println!(
            "  4. Switch engine version (current: {} [{}])",
            engine.name,
            format_name(engine.format_version)
        );
        println!("  5. Exit");
        print!("Select option [1-5]: ");
        let _ = io::stdout().flush();

        let Some(choice) = read_line_trimmed(&mut lock) else {
            println!("\nEOF received. Exiting.");
            return ExitCode::SUCCESS;
        };

        match choice.as_str() {
            "1" => {
                print!("Enter input file path       : ");
                let _ = io::stdout().flush();
                match read_line_trimmed(&mut lock) {
                    Some(p) if !p.is_empty() => {
                        print!("Enter compressed output path: ");
                        let _ = io::stdout().flush();
                        match read_line_trimmed(&mut lock) {
                            Some(p2) if !p2.is_empty() => {
                                let _ = compress_file_with_engine(
                                    engine,
                                    Path::new(&p),
                                    Path::new(&p2),
                                );
                            }
                            _ => eprintln!("Error: Empty output path."),
                        }
                    }
                    _ => eprintln!("Error: Empty input path."),
                }
            }
            "2" => {
                print!("Enter compressed file path  : ");
                let _ = io::stdout().flush();
                match read_line_trimmed(&mut lock) {
                    Some(p) if !p.is_empty() => {
                        print!("Enter restored output path  : ");
                        let _ = io::stdout().flush();
                        match read_line_trimmed(&mut lock) {
                            Some(p2) if !p2.is_empty() => {
                                // Menu auto-switches the decoder by format.
                                let _ = decompress_file_ex(
                                    Some(engine),
                                    false,
                                    Path::new(&p),
                                    Path::new(&p2),
                                );
                            }
                            _ => eprintln!("Error: Empty restored path."),
                        }
                    }
                    _ => eprintln!("Error: Empty compressed path."),
                }
            }
            "3" => {
                print!("Enter compressed archive path: ");
                let _ = io::stdout().flush();
                match read_line_trimmed(&mut lock) {
                    Some(p) if !p.is_empty() => {
                        print!("Enter restored file path     : ");
                        let _ = io::stdout().flush();
                        match read_line_trimmed(&mut lock) {
                            Some(p2) if !p2.is_empty() => {
                                let _ = verify_decompressed_file(Path::new(&p), Path::new(&p2));
                            }
                            _ => eprintln!("Error: Empty restored path."),
                        }
                    }
                    _ => eprintln!("Error: Empty archive path."),
                }
            }
            "4" => {
                print!("{}", print_engines(Some(engine)));
                print!("Enter engine name: ");
                let _ = io::stdout().flush();
                match read_line_trimmed(&mut lock) {
                    Some(name) if !name.is_empty() => match find_engine(&name) {
                        Some(selected) => {
                            engine = selected;
                            println!(
                                "Switched active engine to '{}' [{}] ({}).",
                                engine.name,
                                format_name(engine.format_version),
                                engine.description
                            );
                        }
                        None => eprintln!("Error: Unknown engine '{name}'."),
                    },
                    _ => eprintln!("Error: Empty engine name."),
                }
            }
            "5" => return ExitCode::SUCCESS,
            other => {
                eprintln!("Invalid option '{other}'. Enter 1, 2, 3, 4, or 5.");
            }
        }
    }
}

/// Program entry point: order-independent engine flags, then dispatch
/// (mirrors C `main`). Success exits 0; any failure or bad usage exits 1.
fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().collect();
    let prog = args.first().map(String::as_str).unwrap_or("huffzip");

    let Some(mut engine) = default_engine() else {
        eprintln!("Error: No compression engines registered (enable at least one).");
        return ExitCode::FAILURE;
    };
    let mut pos: Vec<&str> = Vec::new();
    let mut list_engines = false;
    let mut engine_explicit = false;
    let mut parse_flags = true;

    let mut i = 1usize;
    while i < args.len() {
        let arg = args[i].as_str();
        if parse_flags && arg == "--" {
            parse_flags = false;
            i += 1;
            continue;
        }
        if parse_flags && (arg == "-h" || arg == "--help") {
            print_usage(prog, Some(engine));
            return ExitCode::SUCCESS;
        }
        if parse_flags && arg == "--list-engines" {
            list_engines = true;
            i += 1;
            continue;
        }
        if parse_flags && (arg == "-e" || arg == "--engine") {
            if i + 1 >= args.len() {
                eprintln!("Error: Missing engine name after '{arg}'.");
                eprint!("{}", print_engines(Some(engine)));
                return ExitCode::FAILURE;
            }
            let name = args[i + 1].as_str();
            match find_engine(name) {
                Some(found) => {
                    engine = found;
                    engine_explicit = true;
                }
                None => {
                    eprintln!("Error: Unknown engine '{name}'.");
                    eprint!("{}", print_engines(Some(engine)));
                    return ExitCode::FAILURE;
                }
            }
            i += 2;
            continue;
        }
        if parse_flags && arg.starts_with("--engine=") {
            let name = &arg["--engine=".len()..];
            match find_engine(name) {
                Some(found) => {
                    engine = found;
                    engine_explicit = true;
                }
                None => {
                    eprintln!("Error: Unknown engine '{name}'.");
                    eprint!("{}", print_engines(Some(engine)));
                    return ExitCode::FAILURE;
                }
            }
            i += 1;
            continue;
        }

        if pos.len() >= 4 {
            eprintln!("Error: Too many arguments.");
            print_usage(prog, Some(engine));
            return ExitCode::FAILURE;
        }
        pos.push(arg);
        i += 1;
    }

    if list_engines || (pos.len() == 1 && pos[0] == "engines") {
        print!("{}", print_engines(Some(engine)));
        return ExitCode::SUCCESS;
    }

    if pos.is_empty() || (pos.len() == 1 && pos[0] == "menu") {
        return run_interactive_menu(engine);
    }

    if pos.len() == 3 && pos[0] == "compress" {
        return match compress_file_with_engine(engine, Path::new(pos[1]), Path::new(pos[2])) {
            Ok(()) => ExitCode::SUCCESS,
            Err(_) => ExitCode::FAILURE,
        };
    }

    if pos.len() == 3 && pos[0] == "decompress" {
        // Without -e: auto-pick the compatible engine for the detected format.
        let result = if engine_explicit {
            decompress_file_ex(Some(engine), true, Path::new(pos[1]), Path::new(pos[2]))
        } else {
            decompress_file_ex(None, false, Path::new(pos[1]), Path::new(pos[2]))
        };
        return match result {
            Ok(()) => ExitCode::SUCCESS,
            Err(_) => ExitCode::FAILURE,
        };
    }

    if pos.len() == 3 && pos[0] == "verify" {
        return match verify_decompressed_file(Path::new(pos[1]), Path::new(pos[2])) {
            Ok(()) => ExitCode::SUCCESS,
            Err(_) => ExitCode::FAILURE,
        };
    }

    print_usage(prog, Some(engine));
    ExitCode::FAILURE
}
