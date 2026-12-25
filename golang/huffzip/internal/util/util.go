// Package util provides portable little-endian serialization helpers.
//
// The .huf archive format stores every multi-byte integer in little-endian
// byte order. These helpers are the only place that conversion happens, so
// archives are byte-identical on little- and big-endian hosts alike. They
// mirror put_u16_le / put_u64_le / get_u16_le / get_u64_le in the C version's
// util.c; unlike C, the implementations delegate to encoding/binary instead
// of hand-rolled shifts, which is the idiomatic Go spelling of the same
// byte-level contract.
package util

import "encoding/binary"

// PutUint16LE serializes val as two little-endian bytes into dst.
// dst must have room for at least 2 bytes (mirrors the C put_u16_le contract).
func PutUint16LE(dst []byte, val uint16) {
	binary.LittleEndian.PutUint16(dst, val)
}

// PutUint64LE serializes val as eight little-endian bytes into dst.
// dst must have room for at least 8 bytes (mirrors the C put_u64_le contract).
func PutUint64LE(dst []byte, val uint64) {
	binary.LittleEndian.PutUint64(dst, val)
}

// GetUint16LE deserializes a little-endian uint16 from the first 2 bytes of
// src. src must have at least 2 valid bytes.
func GetUint16LE(src []byte) uint16 {
	return binary.LittleEndian.Uint16(src)
}

// GetUint64LE deserializes a little-endian uint64 from the first 8 bytes of
// src. src must have at least 8 valid bytes.
func GetUint64LE(src []byte) uint64 {
	return binary.LittleEndian.Uint64(src)
}

// PutUint64BE serializes val as eight big-endian bytes into dst.
// dst must have room for at least 8 bytes. It mirrors the C put_u64_be
// helper, used by the 64-bit accumulator bitstream (engine v2/v3) when it
// flushes whole 64-bit words to the payload.
func PutUint64BE(dst []byte, val uint64) {
	binary.BigEndian.PutUint64(dst, val)
}

// GetUint64BE deserializes a big-endian uint64 from the first 8 bytes of
// src. src must have at least 8 valid bytes. It mirrors the C get_u64_be
// helper (the inverse of PutUint64BE).
func GetUint64BE(src []byte) uint64 {
	return binary.BigEndian.Uint64(src)
}
