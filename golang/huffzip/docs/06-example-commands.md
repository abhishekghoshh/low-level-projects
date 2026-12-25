# 5. Example Commands

[← Back to README](../README.md)

## Direct CLI Mode

```bash
# 1. Compress a file
./build/huffzip compress sample.txt sample.huf

# 2. Decompress and automatically verify SHA-256 (auto-detects HUF1/HUF2)
./build/huffzip decompress sample.huf sample_restored.txt

# 3. Independently verify any restored file against the archive's stored SHA-256
./build/huffzip verify sample.huf sample_restored.txt
```

## Interactive Menu Mode

Run with no arguments (or the explicit `menu` argument) to enter file paths interactively at runtime; choose `1`–`3` for the three operations and `4` (or EOF, e.g. Ctrl-D) to exit:

```bash
./build/huffzip
```

```text

=== Huffman File Compression & SHA-256 Verifier ===
  1. Compress a file
  2. Decompress a file (with automatic SHA-256 check)
  3. Verify a decompressed file against a compressed archive
  4. Exit
Select option [1-4]: 1
Enter input file path      : sample.txt
Enter compressed output path: sample.huf
Compression complete!
  Input file      : sample.txt (28 bytes)
  Output file     : sample.huf (168 bytes [header: 156, payload: 12])
  Size ratio      : 600.00% of original
  Original SHA-256: 4a265052710d717e93b509e62dac75216d581618b2fa81f61c12b033d6fa4006
```

[← Back to README](../README.md)

## Engine Selection

Three pluggable engines (default is the newest registered — v3 when enabled). `-e`/`--engine`/`--engine=NAME` may appear **before or after** the subcommand:

```bash
./build/huffzip --list-engines          # or: ./build/huffzip engines
./build/huffzip -e v1 compress sample.txt sample_v1.huf   # HUF1, baseline
./build/huffzip --engine=v2 compress sample.txt sample_v2.huf  # HUF1, fast (byte-identical to v1)
./build/huffzip compress -e v3 sample.txt sample_v3.huf   # HUF2, canonical (also the default)
```

v1 and v2 archives are byte-identical; v3 writes the compact HUF2 container (304-byte header vs HUF1's 48 + 9·N). Decompression without `-e` auto-detects the format from the archive magic and picks the newest compatible engine; an explicit mismatched `-e` fails cleanly with guidance and leaves no partial output:

```bash
./build/huffzip decompress sample_v1.huf out.txt   # auto: newest HUF1 engine (v2)
./build/huffzip -e v3 decompress sample_v3.huf out.txt  # explicit match: OK
./build/huffzip -e v1 decompress sample_v3.huf out.txt  # ERROR: format mismatch, exit 1
./build/huffzip -h                                  # usage + engine list
```

## Interactive Menu Mode (engine-aware)

The menu shows the active engine/format, compresses in the current engine's format (option 1), auto-detects/auto-switches the decoder on decompress (option 2), verifies both formats (option 3), and switches engines live (option 4, exit is now option 5):

```text
=== Huffman Compressor & SHA-256 Verifier (Engine: v3 [HUF2]) ===
  1. Compress a file (writes HUF2 via v3)
  2. Decompress a file (auto-detects HUF1/HUF2 + SHA-256 check)
  3. Verify a decompressed file against a HUF1/HUF2 archive
  4. Switch engine version (current: v3 [HUF2])
  5. Exit
Select option [1-5]: 4
Available engines:
  v1    [HUF1]          Baseline bit-by-bit codec with pointer-based tree decoder
  v2    [HUF1]          64-bit accumulator, packed codes, 4-way histogram & 12-bit flat LUT
  v3    [HUF2] [active] Canonical Huffman (compact HUF2 header, 64-bit accum, treeless LUT decode)
Enter engine name: v1
Switched active engine to 'v1' [HUF1] (...).
```
