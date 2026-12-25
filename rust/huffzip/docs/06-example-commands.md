# 5. Example Commands

[← Back to README](../README.md)

## Direct CLI Mode

```bash
# 1. Compress a file (default engine: v3 → HUF2)
cargo run --release -- compress sample.txt sample.huf

# 2. Decompress and automatically verify SHA-256
#    (format auto-detected from the archive magic — HUF1 and HUF2 both work)
cargo run --release -- decompress sample.huf sample_restored.txt

# 3. Independently verify any restored file against the archive's stored SHA-256
cargo run --release -- verify sample.huf sample_restored.txt
```

## Engine Selection (`-e` is order-independent)

`-e`/`--engine`/`--engine=NAME` may appear **before or after** the subcommand; `--` ends flag parsing:

```bash
# List registered engines (name, format tag, [active], description)
cargo run --release -- --list-engines
cargo run --release -- engines

# Compress with a specific engine (v1/v2 → HUF1 byte-identical; v3 → HUF2)
cargo run --release -- -e v1 compress sample.txt sample_v1.huf
cargo run --release -- compress sample.txt sample_v2.huf --engine=v2
cargo run --release -- --engine v3 compress sample.txt sample_v3.huf

# Decompress: explicit matching engine (strict) …
cargo run --release -- -e v3 decompress sample_v3.huf restored.txt
cargo run --release -- decompress sample_v1.huf restored.txt   # auto-detects HUF1

# … or auto (no -e): newest registered engine for the detected format
cargo run --release -- decompress sample_v3.huf restored.txt

# Mismatched explicit engine is rejected cleanly (nonzero exit, no output):
cargo run --release -- -e v1 decompress sample_v3.huf restored.txt
# Error: Archive 'sample_v3.huf' uses format HUF2, but engine 'v1' supports HUF1.
#        Omit -e for auto-detection or pick a HUF2-compatible engine.

# Usage (formats + default engine + listing), exit 0:
cargo run --release -- -h
```

## Interactive Menu Mode

Run with no arguments (or the `menu` verb) to enter file paths interactively at runtime:

```bash
cargo run --release --
# === Huffman Compressor & SHA-256 Verifier (Engine: v3 [HUF2]) ===
#   1. Compress a file (writes HUF2 via v3)
#   2. Decompress a file (auto-detects HUF1/HUF2 + SHA-256 check)
#   3. Verify a decompressed file against a HUF1/HUF2 archive
#   4. Switch engine version (current: v3 [HUF2])
#   5. Exit
```

Menu option 4 lists the registered engines and switches the active one live (`Enter engine name: v1` → `Switched active engine to 'v1' [HUF1] (...)`); menu compress then writes HUF1, while menu decompress still auto-detects either format.

[← Back to README](../README.md)
