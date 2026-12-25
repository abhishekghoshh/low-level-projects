// Package huffman builds the deterministic Huffman tree and code table.
//
// Determinism is the load-bearing property of huffzip: the encoder and the
// decoder must rebuild the *identical* tree from the frequency table alone,
// on every platform. Leaves are inserted in ascending byte order and the
// min-heap is ordered by (freq, id) — leaf id is the byte value, internal
// ids start at 256 and increment — giving a strict total order, so heap
// internals can never influence the result. This mirrors huffman.c in the C
// version exactly; Go's container/heap is used because (freq, id) being a
// total order makes pop results independent of the heap's array layout.
package huffman

import "container/heap"

// MaxSymbols is the number of possible byte values (0..255).
const MaxSymbols = 256

// Node is one node of the Huffman tree. Leaf nodes carry a Symbol; internal
// nodes carry Left/Right children. ID is the unique tie-breaker used by the
// (freq, id) ordering: the byte value for leaves, 256+ for internal nodes.
type Node struct {
	Freq   uint64
	ID     uint32
	Symbol byte
	IsLeaf bool
	Left   *Node
	Right  *Node
}

// Code is one symbol's Huffman code: a slice-of-bits stored in a fixed
// array so codes up to 255 bits are safe (no 64-bit integer packing, which
// would overflow on pathological deep trees). Bits[i] is 0 or 1; only the
// first Length entries are meaningful. Mirrors the C HuffmanCode struct.
type Code struct {
	Bits   [MaxSymbols]byte
	Length uint16
}

// nodeLess is the strict weak ordering for the min-heap: lower frequency
// first, ties broken by the unique node id. Because ids are unique, every
// comparison is strict and the order is total — this is the single source
// of determinism in tree construction.
func nodeLess(a, b *Node) bool {
	if a.Freq != b.Freq {
		return a.Freq < b.Freq
	}
	return a.ID < b.ID
}

// nodeHeap is a min-heap of Huffman nodes ordered by nodeLess. It implements
// heap.Interface so tree construction can use the standard container/heap
// machinery instead of hand-rolled sift operations.
type nodeHeap []*Node

// Len reports the number of nodes currently in the heap.
func (h nodeHeap) Len() int { return len(h) }

// Less reports whether node i orders before node j under the (freq, id)
// total order.
func (h nodeHeap) Less(i, j int) bool { return nodeLess(h[i], h[j]) }

// Swap exchanges nodes i and j. container/heap calls Swap (not direct index
// assignment) so the heap invariant can be maintained.
func (h nodeHeap) Swap(i, j int) { h[i], h[j] = h[j], h[i] }

// Push inserts x (a *Node) into the heap. Ownership passes to the heap.
func (h *nodeHeap) Push(x any) { *h = append(*h, x.(*Node)) }

// Pop removes and returns the minimum node (a *Node). Ownership passes to
// the caller.
func (h *nodeHeap) Pop() any {
	old := *h
	n := len(old)
	node := old[n-1]
	old[n-1] = nil // avoid memory leak in the backing array
	*h = old[:n-1]
	return node
}

// Build constructs the deterministic Huffman tree for a frequency table.
//
// Leaves are inserted in ascending byte order (0..255) with id = byte value;
// repeatedly the two minima are popped (left = first pop, right = second),
// merged under a new internal parent whose freq is the sum and whose id
// increments from 256, and pushed back. An all-zero table (empty file)
// returns nil. A single-symbol table returns the lone leaf as root.
//
// The returned tree is owned by the caller; Go's garbage collector reclaims
// it, so there is no free_huffman_tree step as in C.
func Build(freq *[MaxSymbols]uint64) *Node {
	h := &nodeHeap{}
	heap.Init(h)
	for s := 0; s < MaxSymbols; s++ {
		if freq[s] > 0 {
			heap.Push(h, &Node{
				Freq:   freq[s],
				ID:     uint32(s),
				Symbol: byte(s),
				IsLeaf: true,
			})
		}
	}
	if h.Len() == 0 {
		return nil // Empty file: no symbols, no tree.
	}

	nextID := uint32(MaxSymbols)
	for h.Len() > 1 {
		left := heap.Pop(h).(*Node)
		right := heap.Pop(h).(*Node)
		parent := &Node{
			Freq:   left.Freq + right.Freq,
			ID:     nextID,
			IsLeaf: false,
			Left:   left,
			Right:  right,
		}
		nextID++
		heap.Push(h, parent)
	}
	return heap.Pop(h).(*Node)
}

// GenerateCodes produces the Huffman bit code for every symbol via DFS
// (left = 0, right = 1). Absent symbols get a zero-length code. A nil root
// yields an all-zero table; a lone-leaf root yields the single 1-bit code
// "0" for its symbol (a zero-length code would loop forever on decode).
func GenerateCodes(root *Node) [MaxSymbols]Code {
	var codes [MaxSymbols]Code
	if root == nil {
		return codes
	}
	if root.IsLeaf {
		codes[root.Symbol].Bits[0] = 0
		codes[root.Symbol].Length = 1
		return codes
	}
	var path [MaxSymbols]byte
	generateCodesRec(root, &codes, &path, 0)
	return codes
}

// generateCodesRec is the DFS workhorse: at a leaf it copies the path bits
// gathered so far into codes[symbol]; otherwise it recurses left with a 0
// bit appended and right with a 1 bit appended.
func generateCodesRec(node *Node, codes *[MaxSymbols]Code, path *[MaxSymbols]byte, depth uint16) {
	if node.IsLeaf {
		copy(codes[node.Symbol].Bits[:], path[:depth])
		codes[node.Symbol].Length = depth
		return
	}
	path[depth] = 0
	generateCodesRec(node.Left, codes, path, depth+1)
	path[depth] = 1
	generateCodesRec(node.Right, codes, path, depth+1)
}
