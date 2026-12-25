// Code-length extraction and Kraft limiting for the HUF2 canonical format.
//
// These helpers mirror extract_depths / limit_code_lengths in C's
// engine_v3.c. They live in package huffman (rather than in the engine
// package) because header.PrepareHeader needs them, and the engine package
// imports header — housing them here keeps the dependency graph acyclic
// with no behavioral difference from C.
package huffman

// MaxTreeNodes is the maximum number of nodes in a Huffman tree over a
// 256-symbol alphabet: 256 leaves + 255 internal nodes (mirrors C's
// MAX_TREE_NODES).
const MaxTreeNodes = 2*MaxSymbols - 1

// ExtractDepths records per-symbol code lengths (tree depths) via DFS:
// lengths[symbol] receives the depth of the symbol's leaf (0 for absent
// symbols when the caller zeroed the table). maxDepth tracks the running
// maximum depth. This mirrors C's extract_depths; left/right order is
// irrelevant to depths.
func ExtractDepths(root *Node, lengths *[MaxSymbols]uint16, depth uint16, maxDepth *uint16) {
	if root == nil {
		return
	}
	if root.IsLeaf {
		lengths[root.Symbol] = depth
		if depth > *maxDepth {
			*maxDepth = depth
		}
		return
	}
	ExtractDepths(root.Left, lengths, depth+1, maxDepth)
	ExtractDepths(root.Right, lengths, depth+1, maxDepth)
}

// LimitCodeLengths clamps lengths to maxBits while preserving exact Kraft
// equality sum(2^(maxBits-L_i)) == 2^maxBits (for two or more symbols),
// mirroring C's limit_code_lengths exactly, including tie-breaks:
//
//   - Lengths above maxBits are first clamped down to maxBits.
//   - Over-subscription is resolved by deepening the longest eligible
//     symbol (length < maxBits); ties go to the lowest frequency, and
//     further ties to the lowest symbol (the first found wins).
//   - Under-subscription is reclaimed by shortening the highest-frequency
//     symbol with length > 1 whose Kraft gain fits the deficit; ties go
//     to the lowest symbol.
//
// Single-symbol tables (length 1) are intentionally untouched: the caller
// handles them before calling, and every candidate here requires
// length > 1 to shorten, so a lone length-1 entry is never modified.
func LimitCodeLengths(lengths *[MaxSymbols]uint16, freq *[MaxSymbols]uint64, maxBits uint) {
	target := uint64(1) << maxBits
	var kraft uint64

	for s := 0; s < MaxSymbols; s++ {
		if lengths[s] > 0 {
			if uint(lengths[s]) > maxBits {
				lengths[s] = uint16(maxBits)
			}
			kraft += uint64(1) << (maxBits - uint(lengths[s]))
		}
	}

	// Resolve over-subscription by deepening longest eligible symbol.
	for kraft > target {
		best := -1
		for s := 0; s < MaxSymbols; s++ {
			if lengths[s] > 0 && uint(lengths[s]) < maxBits {
				if best < 0 ||
					lengths[s] > lengths[best] ||
					(lengths[s] == lengths[best] && freq[s] < freq[best]) {
					best = s
				}
			}
		}
		if best < 0 {
			break // No eligible symbol (degenerate); header validation catches it.
		}
		lengths[best]++
		kraft -= uint64(1) << (maxBits - uint(lengths[best]))
	}

	// Reclaim under-subscription by shortening highest-frequency symbol.
	for kraft < target {
		deficit := target - kraft
		best := -1
		for s := 0; s < MaxSymbols; s++ {
			if lengths[s] > 1 {
				gain := uint64(1) << (maxBits - uint(lengths[s]))
				if gain <= deficit {
					if best < 0 || freq[s] > freq[best] {
						best = s
					}
				}
			}
		}
		if best < 0 {
			break
		}
		gain := uint64(1) << (maxBits - uint(lengths[best]))
		lengths[best]--
		kraft += gain
	}
}
