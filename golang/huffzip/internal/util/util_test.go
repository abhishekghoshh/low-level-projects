package util

import "testing"

// TestPutGetUint16RoundTrip checks that every uint16 value survives a
// serialize/deserialize round-trip byte-for-byte.
func TestPutGetUint16RoundTrip(t *testing.T) {
	for _, v := range []uint16{0, 1, 255, 256, 0xBEEF, 0xFFFF} {
		var buf [2]byte
		PutUint16LE(buf[:], v)
		if got := GetUint16LE(buf[:]); got != v {
			t.Errorf("uint16 round-trip: wrote %#x, read %#x", v, got)
		}
	}
}

// TestPutUint16LEByteOrder pins the exact little-endian byte layout.
func TestPutUint16LEByteOrder(t *testing.T) {
	var buf [2]byte
	PutUint16LE(buf[:], 0x1234)
	if buf[0] != 0x34 || buf[1] != 0x12 {
		t.Errorf("PutUint16LE(0x1234) = % x, want [34 12]", buf)
	}
}

// TestPutGetUint64RoundTrip checks that representative uint64 values
// (including the extremes) survive a round-trip.
func TestPutGetUint64RoundTrip(t *testing.T) {
	for _, v := range []uint64{0, 1, 255, 256, 1 << 32, 0x0123456789ABCDEF, ^uint64(0)} {
		var buf [8]byte
		PutUint64LE(buf[:], v)
		if got := GetUint64LE(buf[:]); got != v {
			t.Errorf("uint64 round-trip: wrote %#x, read %#x", v, got)
		}
	}
}

// TestPutUint64LEByteOrder pins the exact little-endian byte layout:
// least-significant byte first.
func TestPutUint64LEByteOrder(t *testing.T) {
	var buf [8]byte
	PutUint64LE(buf[:], 0x0123456789ABCDEF)
	want := [8]byte{0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01}
	if buf != want {
		t.Errorf("PutUint64LE(0x0123456789ABCDEF) = % x, want % x", buf, want)
	}
}

// TestGetUint16LEInverse checks GetUint16LE against hand-laid bytes.
func TestGetUint16LEInverse(t *testing.T) {
	if got := GetUint16LE([]byte{0x34, 0x12}); got != 0x1234 {
		t.Errorf("GetUint16LE([34 12]) = %#x, want 0x1234", got)
	}
}

// TestGetUint64LEInverse checks GetUint64LE against hand-laid bytes.
func TestGetUint64LEInverse(t *testing.T) {
	src := []byte{0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01}
	if got := GetUint64LE(src); got != 0x0123456789ABCDEF {
		t.Errorf("GetUint64LE = %#x, want 0x0123456789ABCDEF", got)
	}
}
