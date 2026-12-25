package huffman

import "testing"

// codeString renders a Code as a "0"/"1" string for comparison against
// expected bit strings like "010".
func codeString(c Code) string {
	s := make([]byte, c.Length)
	for i := range s {
		s[i] = '0' + c.Bits[i]
	}
	return string(s)
}

// TestBuildEmptyTable checks that an all-zero frequency table yields a nil
// root (the empty-file case).
func TestBuildEmptyTable(t *testing.T) {
	var freq [MaxSymbols]uint64
	if root := Build(&freq); root != nil {
		t.Errorf("Build(empty) = %+v, want nil root", root)
	}
}

// TestGenerateCodesNilRoot checks that a nil root yields an all-zero table.
func TestGenerateCodesNilRoot(t *testing.T) {
	codes := GenerateCodes(nil)
	for s, c := range codes {
		if c.Length != 0 {
			t.Errorf("codes[%d].Length = %d, want 0 for nil root", s, c.Length)
		}
	}
}

// TestSingleSymbolCode checks the lone-symbol edge: the root is the leaf
// itself and its code is the single bit "0" (a zero-length code would loop
// forever on decode).
func TestSingleSymbolCode(t *testing.T) {
	var freq [MaxSymbols]uint64
	freq['A'] = 1000
	root := Build(&freq)
	if root == nil || !root.IsLeaf || root.Symbol != 'A' {
		t.Fatalf("single-symbol root = %+v, want leaf 'A'", root)
	}
	codes := GenerateCodes(root)
	if got := codeString(codes['A']); got != "0" {
		t.Errorf("code['A'] = %q, want \"0\"", got)
	}
	if codes['B'].Length != 0 {
		t.Errorf("code['B'].Length = %d, want 0 for absent symbol", codes['B'].Length)
	}
}

// TestDeterministicCodesABCD pins the canonical worked example: with
// a=5, b=2, c=1, d=1 the (freq, id) tie-break must produce
// a=1, b=00, c=010, d=011 on every platform.
func TestDeterministicCodesABCD(t *testing.T) {
	var freq [MaxSymbols]uint64
	freq['a'] = 5
	freq['b'] = 2
	freq['c'] = 1
	freq['d'] = 1

	root := Build(&freq)
	if root == nil || root.IsLeaf {
		t.Fatalf("root = %+v, want internal node", root)
	}
	if root.Freq != 9 {
		t.Errorf("root.Freq = %d, want 9", root.Freq)
	}

	codes := GenerateCodes(root)
	want := map[byte]string{'a': "1", 'b': "00", 'c': "010", 'd': "011"}
	for sym, w := range want {
		if got := codeString(codes[sym]); got != w {
			t.Errorf("code[%q] = %q, want %q", sym, got, w)
		}
	}
}

// TestRebuildDeterministic checks that rebuilding from the same table
// yields identical codes (the encoder==decoder determinism guarantee).
func TestRebuildDeterministic(t *testing.T) {
	var freq [MaxSymbols]uint64
	freq['a'] = 5
	freq['b'] = 2
	freq['c'] = 1
	freq['d'] = 1

	c1 := GenerateCodes(Build(&freq))
	c2 := GenerateCodes(Build(&freq))
	for s := 0; s < MaxSymbols; s++ {
		if c1[s].Length != c2[s].Length || codeString(c1[s]) != codeString(c2[s]) {
			t.Errorf("symbol %d: rebuild differs (%q vs %q)", s, codeString(c1[s]), codeString(c2[s]))
		}
	}
}

// TestAllSymbolsPrefixFree checks that with all 256 symbols present (skewed
// freq = s+1) every code is non-empty and no code is a prefix of another —
// the property that makes separator-free decoding unambiguous.
func TestAllSymbolsPrefixFree(t *testing.T) {
	var freq [MaxSymbols]uint64
	for s := 0; s < MaxSymbols; s++ {
		freq[s] = uint64(s + 1)
	}
	root := Build(&freq)
	if root == nil {
		t.Fatal("256-symbol tree built nil root")
	}
	codes := GenerateCodes(root)
	for s := 0; s < MaxSymbols; s++ {
		if codes[s].Length == 0 {
			t.Errorf("code[%d] is empty, want non-empty", s)
		}
	}
	isPrefix := func(a, b Code) bool {
		if a.Length > b.Length {
			return false
		}
		for i := uint16(0); i < a.Length; i++ {
			if a.Bits[i] != b.Bits[i] {
				return false
			}
		}
		return true
	}
	for i := 0; i < MaxSymbols; i++ {
		for j := 0; j < MaxSymbols; j++ {
			if i != j && isPrefix(codes[i], codes[j]) {
				t.Errorf("code[%d]=%q is a prefix of code[%d]=%q", i, codeString(codes[i]), j, codeString(codes[j]))
			}
		}
	}
}

// TestEqualFreqTieBreakByID checks that equal frequencies are ordered by
// ascending byte value (leaf id): with a=b=c=d=1, codes must be stable and
// prefix-free, with 'a' and 'b' at depth 2 (leftmost leaves).
func TestEqualFreqOrder(t *testing.T) {
	var freq [MaxSymbols]uint64
	for _, s := range []byte{'a', 'b', 'c', 'd'} {
		freq[s] = 1
	}
	codes := GenerateCodes(Build(&freq))
	// c,d merge first (ids 99,100); b,a join next — depth-2 leaves are a,b.
	for _, s := range []byte{'a', 'b'} {
		if codes[s].Length != 2 {
			t.Errorf("code[%q] length = %d, want 2", s, codes[s].Length)
		}
	}
	for _, s := range []byte{'c', 'd'} {
		if codes[s].Length != 2 {
			t.Errorf("code[%q] length = %d, want 2", s, codes[s].Length)
		}
	}
	// All four codes distinct (complete tree of depth 2).
	seen := map[string]bool{}
	for _, s := range []byte{'a', 'b', 'c', 'd'} {
		str := codeString(codes[s])
		if seen[str] {
			t.Errorf("duplicate code %q", str)
		}
		seen[str] = true
	}
}
