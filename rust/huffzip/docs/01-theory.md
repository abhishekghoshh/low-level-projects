# Theory — What Huffman Coding Is, Why We Need It, and How It Works

[← Back to README](../README.md)

> This page is the *why* behind everything else. The file format is in [01 · Compressed Binary File Format](./02-file-format.md), the step-by-step build is in [02 · Algorithm Walkthrough](./03-algorithm-walkthrough.md), and the exact C mappings are in [03 · Function Reference](./04-function-reference.md). No prior knowledge is assumed.

## 1. The problem: bytes are wasteful when symbols are skewed

A file is a stream of **symbols** — here, bytes (0–255). Writing every symbol in a fixed 8 bits assumes all 256 values are equally likely. Real data never is:

- English text is mostly spaces, `e`, `t`, `a`, `o`… and almost never uses control bytes.
- Log lines repeat the same words, timestamps, and field names.
- Executables have long runs of `0x00` and repeated instruction bytes.

If a symbol occurs 50% of the time, spending 8 bits on it every time wastes bits that could describe rarer symbols. The information-theoretic floor for an alphabet with probabilities \(p_i\) is the **entropy**

$$ H = -\sum_i p_i \log_2 p_i \qquad \text{(bits per symbol)} $$

- Uniform data (random bytes): \(p_i = 1/256\), \(H = 8\) bits/symbol — **nothing can be saved**. (Huffzip still round-trips random data losslessly; the archive is just slightly *larger* because of its header — see §5.)
- Skewed data (text): \(H \approx 3.9\) bits/symbol for English-like feeds — in principle **~51% smaller** than fixed 8-bit coding.

**Huffman coding** (David A. Huffman, 1952) closes most of that gap: it assigns **short codes to frequent symbols and long codes to rare ones**, using the fewest average bits of any prefix code for the given frequencies. It is *lossless* — the decoder recovers the exact bytes — and it is the entropy-coding core inside formats you already know (DEFLATE/gzip, JPEG, MP3, PNG).

## 2. The intuition: a guessing game with evenly split questions

Think of decoding as asking yes/no questions ("is the next bit 0 or 1?") until the symbol is pinned down. A good code asks about the most likely branch first, so common symbols are identified in few questions:

- Fixed 8-bit: every symbol takes exactly 8 questions, rare or not.
- Huffman: `a` (prob 5/9) takes **1 question**, `c`/`d` (prob 1/9) take 3.

The average number of questions is the **expected code length** \(L = \sum f_i \cdot \ell_i / N\) (frequency × length, over total \(N\)). Huffman minimizes \(L\); entropy \(H\) is the lower bound no code can beat (\(H \le L < H + 1\)). For the worked example used throughout these docs — `a=5, b=2, c=1, d=1` — the optimal codes are `a=1, b=00, c=010, d=011`, giving \(L = 15/9 \approx 1.67\) bits/symbol versus entropy \(H \approx 1.66\) — within 0.01 bits of optimal, and 72 bits (9 bytes) shrunk to 15 bits (2 bytes of payload).

## 3. Prefix codes: why decoding needs no separators

Codes are just bit strings concatenated together — there are no commas between symbols. Decoding stays unambiguous only if **no code is a prefix of another** (a *prefix code*):

| Code set | Prefix-free? | Why |
| -------- | ------------ | --- |
| `a=0, b=10, c=110, d=111` | ✅ | `0` never starts another code; walk 0→a, 10→b, 110→c, 111→d. |
| `a=0, b=01, c=11` | ❌ | `0` is a prefix of `01` — a leading `0` is ambiguous until more bits arrive. |

Prefix codes correspond exactly to **binary trees**: leaves are symbols, each internal edge is labeled 0 (left) or 1 (right), and a symbol's code is the path from the root. Decoding is a tree walk — read a bit, go left/right, stop at a leaf — with no backtracking.

The governing constraint is the **Kraft inequality**: codeword lengths \(\ell_i\) admit a prefix code iff \(\sum 2^{-\ell_i} \le 1\). Lengths `1,2,3,3` sum to exactly 1 (a *complete* code — every leaf used); `1,2,3,4` sums to 0.9375 (valid, but wastes space). Huffman's greedy merge (§4) is provably optimal: it achieves the minimum \(L\) allowed by Kraft.

```mermaid
flowchart TB
    R["root · 9"]
    R -- "0" --> Y["Y · 4"]
    R -- "1" --> A["a · 5 → code 1"]
    Y -- "0" --> B["b · 2 → code 00"]
    Y -- "1" --> X["X · 2"]
    X -- "0" --> C["c · 1 → code 010"]
    X -- "1" --> D["d · 1 → code 011"]
```

## 4. The algorithm (and why greedy merging is optimal)

**Idea:** the two rarest symbols can always be placed as deepest siblings without hurting any other symbol's length — so merge them first, replace them by their sum, and repeat. Optimal substructure: the rest of the problem is the same problem on the reduced alphabet, so greedy choices compound into a globally optimal tree.

1. Count frequencies \(f[s]\) for all 256 byte values (one streaming pass).
2. Insert every symbol with \(f[s] > 0\) as a leaf into a min-heap ordered by `(freq, id)`.
3. While more than one node remains: pop the two minima, merge them under a new internal parent (left = first pop, right = second), push the parent back.
4. The last node popped is the root. Walk it (left=0, right=1) to read off each symbol's code.
5. Emit the codes for the input bytes; the decoder rebuilds the *identical* tree from the frequency table stored in the header.

Worked example (`a=5, b=2, c=1, d=1`; ids shown as `(freq, id)`):

```mermaid
flowchart LR
    S0["heap:<br/>a(5,97) b(2,98) c(1,99) d(1,100)"] --> S1["pop c,d → merge X(2,256)<br/>heap: b(2,98) X(2,256) a(5,97)"]
    S1 --> S2["pop b,X → merge Y(4,257)<br/>heap: Y(4,257) a(5,97)"]
    S2 --> S3["pop Y,a → root(9,258)<br/>codes: a=1 b=00 c=010 d=011"]
```

**Why the tie-break `id` matters:** with repetition, equal frequencies are common. Ordering purely by frequency lets heap internals (insertion history, array layout) decide merges — the encoder and decoder could then build *different* trees from the same table and garble the stream. Huffzip breaks every tie with a monotonically increasing unique `id` (leaves: their byte value; internal nodes: 256, 257, …), making the order total and the tree a pure function of the frequency table. This is pinned by `src/huffman.rs`'s unit tests (`a=1, b=00, c=010, d=011`).

```mermaid
flowchart TB
    Q{"Equal<br/>frequencies?"}
    Q -- "no" --> F["lower freq<br/>leaves first"]
    Q -- "yes" --> I["lower unique id<br/>leaves first"]
    I --> D["encoder tree == decoder tree<br/>on every platform"]
```

## 5. Pseudocode

### Compress (two passes over a seekable input)

```text
procedure COMPRESS(input, output):
    freq[0..255] ← 0;  size ← 0;  hash ← SHA256-init()
    for chunk in read_chunks(input, 64 KiB):        # Pass 1
        for byte b in chunk:  freq[b] += 1
        size += len(chunk);  hash.update(chunk)
    tree   ← BUILD_TREE(freq)                       # §4, deterministic
    codes  ← GENERATE_CODES(tree)                   # DFS, left=0 right=1
    pad    ← (8 - (Σ freq[s]·len(codes[s])) mod 8) mod 8
    write_header(output, magic, version=1, pad, symbol_count, size, hash.digest())
    write_freq_table(output, freq)                  # ascending symbol order
    seek(input, 0)                                  # Pass 2
    writer ← BitWriter(output)
    for chunk in read_chunks(input, 64 KiB):
        for byte b in chunk:
            for bit in codes[b]: writer.write_bit(bit)   # MSB-first
    writer.flush()                                  # zero-pad final byte
    assert writer.padding == pad
```

### Build tree + codes

```text
procedure BUILD_TREE(freq):
    heap ← BinaryHeap ordered by (freq, id)  # reversed Ord = min-heap pop order
    for s in 0..255 where freq[s] > 0:
        heap.push(leaf(symbol=s, freq=freq[s], id=s))
    next_id ← 256
    while heap.size > 1:
        left  ← heap.pop_min()
        right ← heap.pop_min()
        heap.push(internal(left, right, freq=left.f+right.f, id=next_id++))
    return heap.pop()              # None if input was empty

procedure GENERATE_CODES(root):
    if root is None: return all-empty table
    if root is leaf: codes[root.symbol] ← "0"      # lone-symbol guard
    else DFS(root, path=[]):
        at leaf: codes[symbol] ← path
        else: DFS(left, path+0); DFS(right, path+1)
```

### Decompress

```text
procedure DECOMPRESS(input, output):
    hdr ← read_header(input)          # strict validation (see §02)
    tree ← BUILD_TREE(hdr.freq)        # identical rebuild — no greedy loss
    reader ← BitReader(input)
    for i in 1..hdr.original_size:
        node ← tree.root
        while node is not leaf:
            node ← (reader.read_bit() == 0) ? node.left : node.right
        emit(node.symbol)              # lone-leaf tree: expect a 0 bit
    verify_clean_eof(reader, hdr.padding_bits)   # exact pad, no trailing bytes
    assert SHA256(output) == hdr.sha256 (constant-time compare)
```

Invariants worth remembering:

- **Code length ≤ 255** — stored as bit arrays, not integers, so even pathological (Fibonacci) frequency distributions can't overflow.
- **Empty input** stores `symbol_count=0`, 0 payload bytes; a **single-symbol** input gets the 1-bit code `0` (a zero-length code would loop forever on decode).
- **Corruption is detected**, not silently mis-decoded: header checks, exact padding/EOF audit, and the SHA-256 re-hash.

## 6. How huffzip implements it (mapping theory → code)

| Theory step | Implementation |
| ----------- | -------------- |
| Count frequencies + integrity digest in one pass | `analyze_input()` in `src/sha256.rs` — 64 KiB streaming chunks, `freq[256]` + size + `sha2` SHA-256 together. |
| Min-heap with deterministic tie-break | `src/huffman.rs`: `HeapEntry`'s `Ord` orders by `(freq, id)` (reversed for `BinaryHeap`); `build_huffman_tree()` merges minima. |
| Codes as root-to-leaf paths | `generate_codes()` / `generate_codes_rec()` — DFS collecting path bits into `HuffmanCode` (≤255 bits). |
| Header carries everything to rebuild | `src/header.rs` writes magic/version/padding/count/size/SHA-256 + ascending frequency table; `read_header()` validates every field. |
| Two-pass streaming encode | `compress_file()` in `src/compress.rs`: Pass 1 analyze → tree/codes → pre-computed padding → header → rewind (`Seek`) → Pass 2 via `BitWriter` (MSB-first, 64 KiB buffered). |
| Tree-walk decode + verification | `decompress_file()`: rebuild tree, `BitReader` walk per bit, `verify_clean_eof()`, independent re-hash with a constant-time digest compare. (Engines v2/v3 decode faster paths — 12-bit LUT + flat/canonical tables — with identical bytes; see [03 · Algorithm Walkthrough](./03-algorithm-walkthrough.md).) |
| Portable wire bytes | `src/util.rs`: explicit little-endian shifts (no struct aliasing) so archives are endian-proof. |

Pseudocode-to-Rust deltas to be aware of: codes are **bit vectors** (not packed integers); padding is **pre-computed** from \(\sum f_s \cdot \ell_s \bmod 8\) so the header is written in one forward pass; and the decoder **re-derives** the tree instead of storing it, which is exactly why determinism (§4) is load-bearing.

## 7. Limits & when Huffman alone is not enough

- **High-entropy data gains nothing:** random/encrypted/already- compressed payloads sit at ~8 bits/symbol; Huffman output ≈ input (+ header). Real compressors (gzip/DEFLATE, zstd) therefore pair Huffman with a dictionary/LZ stage that *creates* skew first.
- **Per-symbol independence:** Huffman assumes symbols are independent; it cannot exploit repeated substrings ("the the the…") — that's LZ77's job, Huffman just entropy-codes its output.
- **Header overhead on tiny inputs:** a 48-byte fixed header + 9 bytes per distinct symbol can dwarf a 3-byte file; huffzip accepts this for self-containment (see [01 · File Format](./02-file-format.md)).
- **Integer-length penalty:** optimal lengths are whole bits, so \(L\) can exceed \(H\) by up to ~1 bit/symbol on adversarial distributions (arithmetic coding removes even that, at higher complexity — not needed here).

## 8. Further grounding

- **Shannon (1948)** — entropy as the information floor any code must respect.
- **Huffman (1952)** — the greedy merge that achieves the minimum expected length for a prefix code.
- **Kraft (1949) / McMillan** — the \(\sum 2^{-\ell_i} \le 1\) feasibility condition prefix codes must satisfy.
- In-tree: the worked example above is executed verbatim by the unit tests in `src/huffman.rs` and the byte-fixture oracle in `tests/oracle.rs`; format details live in [01 · File Format](./02-file-format.md), mechanics in [02 · Algorithm Walkthrough](./03-algorithm-walkthrough.md).

[← Back to README](../README.md)
