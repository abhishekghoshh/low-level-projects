//! Deterministic Huffman tree construction and code generation
//! (`huffman.c` in the C version).
//!
//! Determinism is the load-bearing property of this module: leaves are
//! inserted ascending by byte value and every node carries a unique `id`
//! (leaf id = byte value, internal ids start at 256), so the min-heap order
//! `(freq, id)` is a *total* order. Encoder and decoder therefore rebuild
//! the identical tree from the same frequency table on every platform —
//! `BinaryHeap`'s internal tie behaviour can never leak through because no
//! two nodes ever compare equal.

use std::cmp::Ordering;
use std::collections::BinaryHeap;

use crate::{MAX_CODE_LEN, MAX_SYMBOLS};

/// One node of the Huffman tree.
///
/// Ownership is a linked tree of `Box`es; dropping the root frees the whole
/// tree (the Rust analogue of `free_huffman_tree`).
#[derive(Debug)]
pub struct HuffmanNode {
    /// Total frequency of this subtree (leaf count or sum of children).
    pub freq: u64,
    /// Unique tie-breaker id: byte value for leaves, 256+ for internal nodes.
    pub id: u32,
    /// Byte value for leaves; 0 (ignored) for internal nodes.
    pub symbol: u8,
    /// Whether this node is a symbol leaf.
    pub is_leaf: bool,
    /// Left (0-branch) child; `None` for a leaf.
    pub left: Option<Box<HuffmanNode>>,
    /// Right (1-branch) child; `None` for a leaf.
    pub right: Option<Box<HuffmanNode>>,
}

impl HuffmanNode {
    /// Creates a leaf node for `symbol` with the given frequency.
    /// The leaf id is the byte value itself, per the C ordering rule.
    pub fn leaf(symbol: u8, freq: u64) -> Self {
        HuffmanNode {
            freq,
            id: symbol as u32,
            symbol,
            is_leaf: true,
            left: None,
            right: None,
        }
    }

    /// Creates an internal node joining `left` (first pop, 0-branch) and
    /// `right` (second pop, 1-branch) with frequency `left.freq + right.freq`.
    pub fn internal(left: Box<HuffmanNode>, right: Box<HuffmanNode>, id: u32) -> Self {
        let freq = left.freq + right.freq;
        HuffmanNode {
            freq,
            id,
            symbol: 0,
            is_leaf: false,
            left: Some(left),
            right: Some(right),
        }
    }
}

/// Heap-order wrapper making [`BinaryHeap`] (a max-heap) behave as the C
/// min-heap ordered by `(freq, id)`: the *smallest* `(freq, id)` pops first,
/// and because ids are unique the order is total (no ties to break).
#[derive(Debug)]
struct HeapEntry(Box<HuffmanNode>);

impl PartialEq for HeapEntry {
    /// Equality follows the `(freq, id)` order key.
    fn eq(&self, other: &Self) -> bool {
        self.cmp(other) == Ordering::Equal
    }
}
impl Eq for HeapEntry {}
impl PartialOrd for HeapEntry {
    /// Delegates to the total `(freq, id)` ordering.
    fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
        Some(self.cmp(other))
    }
}
impl Ord for HeapEntry {
    /// Reversed `(freq, id)` comparison so the minimum sits at the heap top.
    fn cmp(&self, other: &Self) -> Ordering {
        other
            .0
            .freq
            .cmp(&self.0.freq)
            .then_with(|| other.0.id.cmp(&self.0.id))
    }
}

/// A Huffman codeword: a vector of 0/1 bits (up to 255 bits).
///
/// Stored as a bit array rather than a packed integer so pathological
/// Fibonacci frequency distributions (depth up to 255) cannot overflow —
/// exactly why the C `HuffmanCode` is `bits[256]` + `length`.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HuffmanCode {
    /// The codeword bits, each 0 or 1, MSB-first (DFS path order).
    pub bits: Vec<u8>,
}

impl HuffmanCode {
    /// Returns the codeword length in bits (0 for an absent symbol).
    pub fn len(&self) -> usize {
        self.bits.len()
    }

    /// Whether the codeword is empty (absent symbol).
    pub fn is_empty(&self) -> bool {
        self.bits.is_empty()
    }
}

/// Builds the deterministic Huffman tree for a frequency table.
///
/// Leaves are inserted ascending 0..255 (skipping zero frequencies) and
/// merged by repeatedly popping the two `(freq, id)` minima; the first pop
/// becomes the left child. Returns `None` for an all-zero table (empty
/// file). A single present symbol yields a lone-leaf root.
pub fn build_huffman_tree(freq: &[u64; MAX_SYMBOLS]) -> Option<Box<HuffmanNode>> {
    let mut heap: BinaryHeap<HeapEntry> = BinaryHeap::new();
    for (s, &f) in freq.iter().enumerate() {
        if f > 0 {
            heap.push(HeapEntry(Box::new(HuffmanNode::leaf(s as u8, f))));
        }
    }
    if heap.is_empty() {
        return None;
    }
    let mut next_id: u32 = MAX_SYMBOLS as u32;
    while heap.len() > 1 {
        let left = heap.pop().expect("heap has >= 2 entries").0;
        let right = heap.pop().expect("heap has >= 2 entries").0;
        heap.push(HeapEntry(Box::new(HuffmanNode::internal(
            left, right, next_id,
        ))));
        next_id += 1;
    }
    heap.pop().map(|e| e.0)
}

/// Generates the Huffman code for every symbol via DFS (left = 0, right = 1).
///
/// A `None` root yields an all-empty table. A lone-leaf root assigns its
/// symbol the 1-bit code `0` (a zero-length code would loop forever on
/// decode). Absent symbols keep length 0.
pub fn generate_codes(root: Option<&HuffmanNode>) -> [HuffmanCode; MAX_SYMBOLS] {
    let mut codes: [HuffmanCode; MAX_SYMBOLS] = std::array::from_fn(|_| HuffmanCode::default());
    let Some(root) = root else { return codes };
    if root.is_leaf {
        codes[root.symbol as usize] = HuffmanCode { bits: vec![0] };
        return codes;
    }
    let mut path: Vec<u8> = Vec::with_capacity(MAX_CODE_LEN);
    generate_codes_rec(root, &mut codes, &mut path);
    codes
}

/// Extracts per-symbol code lengths (tree depths) via DFS — the input to
/// the HUF2 canonical table and its 56-bit cap. Absent symbols keep
/// length 0; a lone-leaf root yields depth 0 (the caller overrides to 1,
/// exactly as C's `huff_prepare_header` does). Mirrors `extract_depths`
/// in C.
pub fn extract_depths(
    root: &HuffmanNode,
    lengths: &mut [u16; MAX_SYMBOLS],
    depth: u16,
    max_depth: &mut u16,
) {
    if root.is_leaf {
        lengths[root.symbol as usize] = depth;
        if depth > *max_depth {
            *max_depth = depth;
        }
        return;
    }
    if let Some(left) = &root.left {
        extract_depths(left, lengths, depth + 1, max_depth);
    }
    if let Some(right) = &root.right {
        extract_depths(right, lengths, depth + 1, max_depth);
    }
}

/// DFS helper: records `path` at each leaf, recursing left with 0 appended
/// and right with 1 appended. Mirrors `generate_codes_rec` in C.
fn generate_codes_rec(
    node: &HuffmanNode,
    codes: &mut [HuffmanCode; MAX_SYMBOLS],
    path: &mut Vec<u8>,
) {
    if node.is_leaf {
        codes[node.symbol as usize] = HuffmanCode { bits: path.clone() };
        return;
    }
    path.push(0);
    if let Some(left) = &node.left {
        generate_codes_rec(left, codes, path);
    }
    path.pop();
    path.push(1);
    if let Some(right) = &node.right {
        generate_codes_rec(right, codes, path);
    }
    path.pop();
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Returns true iff code `a` is a prefix of code `b`.
    fn is_prefix(a: &HuffmanCode, b: &HuffmanCode) -> bool {
        a.len() <= b.len() && a.bits == b.bits[..a.len()]
    }

    /// Formats a code as a `"0"/"1"` string for comparison with C vectors.
    fn code_str(code: &HuffmanCode) -> String {
        code.bits.iter().map(|b| (b + b'0') as char).collect()
    }

    /// Checks the empty-table and single-symbol edges.
    #[test]
    fn empty_and_single_edges() {
        let freq = [0u64; MAX_SYMBOLS];
        assert!(build_huffman_tree(&freq).is_none());
        let codes = generate_codes(None);
        assert!(codes.iter().all(|c| c.is_empty()));

        let mut freq = [0u64; MAX_SYMBOLS];
        freq[b'A' as usize] = 1000;
        let root = build_huffman_tree(&freq).unwrap();
        assert!(root.is_leaf && root.symbol == b'A');
        let codes = generate_codes(Some(&root));
        assert_eq!(code_str(&codes[b'A' as usize]), "0");
        assert!(codes[b'B' as usize].is_empty());
    }

    /// Pins the deterministic worked example: `a=5,b=2,c=1,d=1` must give
    /// `a=1, b=00, c=010, d=011`, and a rebuild must be identical.
    #[test]
    fn deterministic_codes_worked_example() {
        let mut freq = [0u64; MAX_SYMBOLS];
        freq[b'a' as usize] = 5;
        freq[b'b' as usize] = 2;
        freq[b'c' as usize] = 1;
        freq[b'd' as usize] = 1;
        let root = build_huffman_tree(&freq).unwrap();
        assert!(!root.is_leaf);
        assert_eq!(root.freq, 9);
        let codes = generate_codes(Some(&root));
        assert_eq!(code_str(&codes[b'a' as usize]), "1");
        assert_eq!(code_str(&codes[b'b' as usize]), "00");
        assert_eq!(code_str(&codes[b'c' as usize]), "010");
        assert_eq!(code_str(&codes[b'd' as usize]), "011");

        let root2 = build_huffman_tree(&freq).unwrap();
        let codes2 = generate_codes(Some(&root2));
        assert_eq!(codes[..], codes2[..]);
    }

    /// Checks that a frequency tie breaks by id (`c` before `d`, both freq 1,
    /// and `b(2,98)` before the merged `X(2,256)`), matching the C heap.
    #[test]
    fn tie_breaks_by_id() {
        let mut freq = [0u64; MAX_SYMBOLS];
        freq[10] = 1;
        freq[20] = 1;
        freq[30] = 1;
        let root = build_huffman_tree(&freq).unwrap();
        let codes = generate_codes(Some(&root));
        // Merge order: (10,20) -> X(2,256); then X(2,256) vs 30(1,30): 30 pops
        // first as left, X as right. So 30="0", 10="10", 20="11".
        assert_eq!(code_str(&codes[30]), "0");
        assert_eq!(code_str(&codes[10]), "10");
        assert_eq!(code_str(&codes[20]), "11");
    }

    /// Checks all 256 codes are non-empty and prefix-free for a skewed table.
    #[test]
    fn all_symbols_prefix_free() {
        let mut freq = [0u64; MAX_SYMBOLS];
        for (s, f) in freq.iter_mut().enumerate() {
            *f = (s + 1) as u64;
        }
        let root = build_huffman_tree(&freq).unwrap();
        let codes = generate_codes(Some(&root));
        assert!(codes.iter().all(|c| !c.is_empty()));
        for i in 0..MAX_SYMBOLS {
            for j in 0..MAX_SYMBOLS {
                if i != j {
                    assert!(
                        !is_prefix(&codes[i], &codes[j]),
                        "code {i} must not prefix code {j}"
                    );
                }
            }
        }
    }
}
