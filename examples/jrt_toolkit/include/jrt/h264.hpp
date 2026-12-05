// =============================================================================
// jrt/h264.hpp   H.264 Annex-B: NAL splitting, access-unit assembly, codec id
// =============================================================================
// The relay never decodes video; it only needs to know where access units
// (AUs, one coded picture plus its parameter sets) begin and end, and which
// ones are IDR, because the drop policy is "drop to the next IDR".
//
// AuAssembler implements the AU-boundary rule of ITU-T H.264 s7.4.1.2.3 for a
// raw byte stream: once the current AU holds a VCL NAL, the next AUD/SPS/PPS/
// SEI (or types 14..18), or the next slice with first_mb_in_slice == 0, starts
// a new AU. From a bare byte stream an AU is therefore only known to be
// complete when the NEXT one starts: one frame interval of added latency. The
// RTP path (rtp.hpp) has no such cost: the marker bit closes the AU.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace jrt::h264 {

enum : int { kSlice = 1, kIdr = 5, kSei = 6, kSps = 7, kPps = 8, kAud = 9 };

inline int nal_type(uint8_t header) { return header & 0x1F; }

struct Nal {
    size_t off = 0;  // offset of the NAL header byte (first byte after start code)
    size_t len = 0;  // bytes, trailing zero bytes stripped
    int type = 0;
};

// Split an Annex-B buffer (3- or 4-byte start codes) into NAL units.
std::vector<Nal> split(const uint8_t* p, size_t n);

struct AuInfo {
    bool idr = false, sps = false, pps = false, vcl = false;
    int nals = 0;
};
void note_nal(AuInfo& info, uint8_t nal_header);
AuInfo classify(const uint8_t* p, size_t n);

// True if this NAL begins a new AU given the current AU already has a VCL NAL.
bool starts_new_au(const uint8_t* nal, size_t n, bool au_has_vcl);

// "avc1.PPCCLL" (profile_idc, constraint flags, level_idc) from an SPS NAL
// (header byte included), the form WebCodecs and MSE expect. "" if too short.
std::string codec_string(const uint8_t* sps, size_t n);
// Find the first SPS in an Annex-B AU and return its codec string ("" if none).
std::string codec_string_from_au(const uint8_t* p, size_t n);

// The fields a container needs from a sequence parameter set (s7.3.2.1.1):
// coded size after cropping, profile/level for avcC, and the VUI frame rate
// when the encoder signals one.
struct SpsInfo {
    int profile_idc = 0, level_idc = 0;
    uint8_t constraint_flags = 0;
    int chroma_format_idc = 1, bit_depth_luma = 8, bit_depth_chroma = 8;
    int width = 0, height = 0;
    uint32_t num_units_in_tick = 0, time_scale = 0;  // VUI timing; fps = time_scale / (2 * num_units_in_tick)
};
// `nal` points at the SPS NAL header byte. nullopt on a truncated or invalid SPS.
std::optional<SpsInfo> parse_sps(const uint8_t* nal, size_t n);

class AuAssembler {
   public:
    using Sink = std::function<void(std::vector<uint8_t>&& au, const AuInfo& info)>;
    explicit AuAssembler(Sink sink) : sink_(std::move(sink)) {}
    void feed(const uint8_t* p, size_t n);
    void flush();  // end of stream: emit the trailing NAL and the open AU

   private:
    void on_nal(const uint8_t* p, size_t n);
    void emit();
    Sink sink_;
    std::vector<uint8_t> buf_;  // bytes from the current NAL's start code onward
    long nal_begin_ = -1;       // index of the current NAL header in buf_
    size_t scan_ = 0;           // resume point for the next start-code search
    std::vector<uint8_t> au_;
    AuInfo info_;
};

}  // namespace jrt::h264
