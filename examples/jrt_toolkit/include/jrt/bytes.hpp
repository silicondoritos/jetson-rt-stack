// =============================================================================
// jrt/bytes.hpp   big-endian (network order) load/store helpers
// =============================================================================
// Every on-the-wire integer in this repo is big-endian. These helpers are the
// only place byte order is spelled out, so a protocol field can never be read
// with the wrong endianness in one module and the right one in another.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>

namespace jrt {

inline void put_u16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
inline void put_u32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
inline void put_u64(uint8_t* p, uint64_t v) {
    put_u32(p, uint32_t(v >> 32));
    put_u32(p + 4, uint32_t(v));
}
inline uint16_t get_u16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
inline uint32_t get_u32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline uint64_t get_u64(const uint8_t* p) { return (uint64_t(get_u32(p)) << 32) | get_u32(p + 4); }

}  // namespace jrt
