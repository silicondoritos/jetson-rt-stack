#include "jrt/crc.hpp"

#include <array>

namespace jrt {
namespace {

constexpr std::array<uint32_t, 256> make_crc32_table() {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        t[i] = c;
    }
    return t;
}
constexpr auto kCrc32 = make_crc32_table();

constexpr std::array<uint8_t, 256> make_crc8_table() {
    std::array<uint8_t, 256> t{};
    for (int i = 0; i < 256; ++i) {
        uint8_t c = uint8_t(i);
        for (int k = 0; k < 8; ++k) c = (c & 0x80) ? uint8_t((c << 1) ^ 0x07) : uint8_t(c << 1);
        t[i] = c;
    }
    return t;
}
constexpr auto kCrc8 = make_crc8_table();

}  // namespace

uint32_t crc32(const uint8_t* p, size_t n, uint32_t prev) {
    uint32_t c = ~prev;
    for (size_t i = 0; i < n; ++i) c = kCrc32[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return ~c;
}

uint8_t crc8(const uint8_t* p, size_t n) {
    uint8_t c = 0;
    for (size_t i = 0; i < n; ++i) c = kCrc8[c ^ p[i]];
    return c;
}

}  // namespace jrt
