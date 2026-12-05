// =============================================================================
// jrt/fmp4.hpp   fragmented MP4 / CMAF writer for H.264 video (ISO/IEC 14496-12, 23000-19)
// =============================================================================
// Everything the HTTP side (LL-HLS, DASH), the MSE viewer and the recorder
// need from a container, built from scratch so it can be reasoned about byte
// by byte and costs no dependency:
//
//   init segment   ftyp + moov: one video track, avcC built from the stream's
//                  own SPS/PPS, mvex/trex so every sample lives in fragments.
//   fragment       [prft] + moof + mdat: one or more samples. tfhd uses
//                  default-base-is-moof, trun carries per-sample duration,
//                  size and sync flags; tfdt gives the decode time of the
//                  first sample, so fragments are independently placeable.
//   prft           Producer Reference Time: the wall-clock (NTP) instant the
//                  fragment's first frame was captured, against its media
//                  time. Players (dash.js) and our latency tooling read
//                  glass-to-glass delay straight from the stream.
//
// Samples are AVCC (4-byte NAL lengths), with parameter sets and access unit
// delimiters removed: in an 'avc1' track the SPS/PPS live in avcC. The
// pipeline is IDR + P only (no B-frames), so decode and presentation times are
// equal and trun needs no composition offsets.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jrt/h264.hpp"

namespace jrt::fmp4 {

using Bytes = std::vector<uint8_t>;

inline constexpr uint32_t kTimescale = 90'000;  // video convention; 1 tick = 11.1 us

struct VideoConfig {
    std::string codec;  // "avc1.64001F": RFC 6381 string for MSE / HLS CODECS / DASH @codecs
    int width = 0, height = 0;
    h264::SpsInfo sps_info;
    Bytes sps, pps;  // NAL units without start codes
    bool operator==(const VideoConfig& o) const { return sps == o.sps && pps == o.pps; }
};

// SPS + PPS from an Annex-B access unit; nullopt if it carries no usable pair.
std::optional<VideoConfig> config_from_annexb(const uint8_t* au, size_t n);

Bytes init_segment(const VideoConfig& cfg);

// Annex-B access unit -> AVCC sample payload (SPS/PPS/AUD dropped).
Bytes avcc_from_annexb(const uint8_t* au, size_t n);

struct Sample {
    std::shared_ptr<const Bytes> data;  // AVCC
    uint32_t duration = 0;              // kTimescale ticks
    bool key = false;
};

struct FragmentInfo {
    uint32_t sequence = 1;     // mfhd sequence_number: strictly increasing per track
    uint64_t base_dts = 0;     // decode time of the first sample, kTimescale ticks
    int64_t capture_wall_ms = 0;  // > 0: emit prft (wall clock of the first sample's capture)
};
Bytes fragment(const FragmentInfo& info, std::span<const Sample> samples);

// --- reading (tests, tooling) ------------------------------------------------
struct BoxRef {
    uint32_t type = 0;
    size_t off = 0, size = 0, header = 8;  // whole box at [off, off + size)
};
// Top-level (or child) boxes in [p, p + n); stops at the first malformed box.
std::vector<BoxRef> boxes(const uint8_t* p, size_t n);
constexpr uint32_t fourcc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) | (uint32_t(uint8_t(s[2])) << 8) |
           uint32_t(uint8_t(s[3]));
}
std::string fourcc_str(uint32_t t);

// Milliseconds since the Unix epoch -> 64-bit NTP timestamp (RFC 5905).
uint64_t ntp_from_unix_ms(int64_t ms);
int64_t unix_ms_from_ntp(uint64_t ntp);

}  // namespace jrt::fmp4
