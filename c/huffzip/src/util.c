/*
 * util.c — Portable Little-Endian Serialization Helpers
 */

#include "huffzip.h"

/**
 * @brief Serialize a uint16_t in little-endian byte order.
 * @param dst Destination buffer; must have room for at least 2 bytes.
 * @param val Value to serialize.
 */
void put_u16_le(uint8_t *dst, uint16_t val) {
    dst[0] = (uint8_t)(val & 0xFFU);
    dst[1] = (uint8_t)((val >> 8) & 0xFFU);
}

/**
 * @brief Serialize a uint64_t in little-endian byte order.
 * @param dst Destination buffer; must have room for at least 8 bytes.
 * @param val Value to serialize.
 */
void put_u64_le(uint8_t *dst, uint64_t val) {
    for (unsigned i = 0; i < 8; i++) {
        dst[i] = (uint8_t)((val >> (8U * i)) & 0xFFU);
    }
}

/**
 * @brief Deserialize a little-endian uint16_t.
 * @param src Source buffer; must have at least 2 valid bytes.
 * @return The decoded uint16_t value.
 */
uint16_t get_u16_le(const uint8_t *src) {
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
}

/**
 * @brief Deserialize a little-endian uint64_t.
 * @param src Source buffer; must have at least 8 valid bytes.
 * @return The decoded uint64_t value.
 */
uint64_t get_u64_le(const uint8_t *src) {
    uint64_t val = 0;
    for (unsigned i = 0; i < 8; i++) {
        val |= ((uint64_t)src[i]) << (8U * i);
    }
    return val;
}

/**
 * @brief Serialize a uint64_t in big-endian byte order (v2 bitstream words).
 * @param dst Destination buffer; must have room for at least 8 bytes.
 * @param val Value to serialize.
 */
void put_u64_be(uint8_t *dst, uint64_t val) {
    dst[0] = (uint8_t)(val >> 56);
    dst[1] = (uint8_t)(val >> 48);
    dst[2] = (uint8_t)(val >> 40);
    dst[3] = (uint8_t)(val >> 32);
    dst[4] = (uint8_t)(val >> 24);
    dst[5] = (uint8_t)(val >> 16);
    dst[6] = (uint8_t)(val >> 8);
    dst[7] = (uint8_t)(val);
}

/**
 * @brief Deserialize a big-endian uint64_t.
 * @param src Source buffer; must have at least 8 valid bytes.
 * @return The decoded uint64_t value.
 */
uint64_t get_u64_be(const uint8_t *src) {
    return ((uint64_t)src[0] << 56) |
           ((uint64_t)src[1] << 48) |
           ((uint64_t)src[2] << 40) |
           ((uint64_t)src[3] << 32) |
           ((uint64_t)src[4] << 24) |
           ((uint64_t)src[5] << 16) |
           ((uint64_t)src[6] << 8)  |
           ((uint64_t)src[7]);
}
