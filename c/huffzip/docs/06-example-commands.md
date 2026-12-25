# 5. Example Commands

[← Back to README](../README.md)

## Direct CLI Mode

```bash
# 1. Compress a file
./build/huffzip compress sample.txt sample.huf

# 2. Decompress and automatically verify SHA-256
./build/huffzip decompress sample.huf sample_restored.txt

# 3. Independently verify any restored file against the archive's stored SHA-256
./build/huffzip verify sample.huf sample_restored.txt
```

## Interactive Menu Mode

Run with no arguments to enter file paths interactively at runtime:

```bash
./build/huffzip
```

[← Back to README](../README.md)
