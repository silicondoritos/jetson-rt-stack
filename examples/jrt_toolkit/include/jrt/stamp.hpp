// =============================================================================
// jrt/stamp.hpp   visual timestamp: a 1-D barcode carrying wall-clock ms
// =============================================================================
// Transport timestamps can only measure the hops they ride on. Glass-to-glass
// latency (photons at the camera -> pixels on the viewer's screen) has to be
// read off the pixels themselves. A stamp is a row of 48 equal-width cells:
//
//   [1 0 1 0] [32-bit value, MSB first] [CRC-8 of the value] [0 1 0 1]
//    start                                                      stop
//
// 1 = dark, 0 = light, framed by a light quiet zone >= 2 cells wide. The value
// is the encoder's wall clock in ms modulo 2^32. The decoder scans image rows,
// finds the start pattern by run lengths, measures the full stamp span from the
// start's left edge to the stop's right edge (so cell width is estimated over
// 48 cells, not 4), samples cell centres, and accepts a row only if the start,
// stop and CRC all check. A frame's value is the majority over rows.
//
// It is scale- and position-independent, so the same decoder reads a stamp
// drawn straight into synthetic frames AND a stamp displayed on a monitor and
// filmed by the camera (keep it roughly head-on; strong perspective is not
// corrected). A camera exposure straddling two displayed values fails the CRC
// and is skipped rather than reported. web/stamp.js is the identical decoder
// for the browser; tests pin both to the same layout.
// =============================================================================
#pragma once
#include <array>
#include <cstdint>
#include <optional>

namespace jrt::stamp {

inline constexpr int kCells = 48;
inline constexpr int kQuiet = 2;  // quiet-zone cells on every side
inline constexpr uint8_t kDark = 16, kLight = 235;

std::array<uint8_t, kCells> pattern(uint32_t value);
inline int footprint_w(int cell) { return (kCells + 2 * kQuiet) * cell; }
inline int footprint_h(int cell, int bar_h) { return bar_h + 2 * kQuiet * cell; }

// Draw into an 8-bit luma plane; (x, y) is the top-left of the quiet zone.
void draw(uint8_t* luma, int stride, int width, int height, int x, int y, int cell, int bar_h,
          uint32_t value);

std::optional<uint32_t> decode_row(const uint8_t* row, int width);
std::optional<uint32_t> decode(const uint8_t* luma, int stride, int width, int height,
                               int row_step = 2, int min_votes = 2);

// Signed difference (now - stamp) in ms, robust to the mod 2^32 wrap.
inline int32_t age_ms(int64_t now_wall_ms, uint32_t stamp) {
    return int32_t(uint32_t(now_wall_ms) - stamp);
}

}  // namespace jrt::stamp
