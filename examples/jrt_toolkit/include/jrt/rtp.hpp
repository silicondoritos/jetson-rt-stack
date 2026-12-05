// =============================================================================
// jrt/rtp.hpp   RTP (RFC 3550) parsing + H.264 depacketization (RFC 6184)
// =============================================================================
// The device path hands encoded video from the encoder process to jrt-push over
// RTP on loopback UDP (GStreamer rtph264pay -> udpsink). Two properties make it
// the right local transport here:
//   * exact AU boundaries at zero added latency: the marker bit is set on the
//     last packet of each access unit, so an AU is emitted the instant its last
//     packet arrives (a raw Annex-B pipe can only close an AU when the next
//     one begins, see h264.hpp);
//   * the encoder can never be back-pressured: a datagram socket drops rather
//     than blocks, matching the repo-wide rule that nothing downstream may
//     stall the camera/encoder.
//
// Supported: packetization-mode 0/1 (single NAL, STAP-A, FU-A), which is what
// rtph264pay and ffmpeg's RTP muxer emit. STAP-B/MTAP/FU-B mark the AU corrupt.
// Loss handling is conservative: any sequence gap, a missing marker, or a
// broken fragment marks the AU corrupt; the caller drops it and waits for the
// next IDR, since every later P-frame would reference a broken picture.
// A source that restarts (new SSRC, or sequence numbers that begin again) is
// picked up at once instead of being discarded as late packets.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "jrt/h264.hpp"

namespace jrt::rtp {

struct Packet {
    bool marker = false;
    uint8_t pt = 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    uint32_t ssrc = 0;
    const uint8_t* payload = nullptr;
    size_t len = 0;
};

// Parse an RTP datagram (CSRCs, header extension and padding handled).
bool parse(const uint8_t* p, size_t n, Packet& out);

struct DepackStats {
    uint64_t packets = 0, lost = 0, late = 0, aus = 0, corrupt_aus = 0, unsupported = 0, restarts = 0;
};

class H264Depacketizer {
   public:
    using Sink = std::function<void(std::vector<uint8_t>&& au, const h264::AuInfo& info,
                                    uint32_t rtp_ts, bool corrupt)>;
    explicit H264Depacketizer(Sink sink) : sink_(std::move(sink)) {}
    void push(const Packet& pkt);
    // The source started over (new RTSP session, encoder restart): forget sequence and fragment
    // state. Also done automatically on an SSRC change or two in-sequence "old" packets.
    void restart();
    const DepackStats& stats() const { return st_; }

   private:
    void emit(bool corrupt_extra);
    void append_nal(const uint8_t* p, size_t n);
    Sink sink_;
    std::vector<uint8_t> au_;
    h264::AuInfo info_;
    uint32_t ts_ = 0;
    bool have_ts_ = false, corrupt_ = false, in_fu_ = false;
    // Nothing received yet since start or restart(): there is no earlier sequence number to show that
    // the first packets were lost, so the first AU is only trusted if it visibly starts at the beginning.
    bool first_ = true;
    int32_t last_seq_ = -1, bad_seq_ = -1;
    uint32_t ssrc_ = 0;
    DepackStats st_;
};

}  // namespace jrt::rtp
