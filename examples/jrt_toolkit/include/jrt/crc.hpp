// =============================================================================
// jrt/crc.hpp   CRC-32 (IEEE 802.3) and CRC-8 (SMBus, poly 0x07)
// =============================================================================
// crc32: payload integrity for wire frames. Incremental: pass the previous
//        result as `prev` to continue a running CRC across buffers.
//        check("123456789") == 0xCBF43926.
// crc8 : guards the 32-bit value in a visual timestamp stamp (stamp.hpp), where
//        a single misread cell must be rejected rather than reported as latency.
//        check("123456789") == 0xF4.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>

namespace jrt {

uint32_t crc32(const uint8_t* p, size_t n, uint32_t prev = 0);
uint8_t crc8(const uint8_t* p, size_t n);

}  // namespace jrt
