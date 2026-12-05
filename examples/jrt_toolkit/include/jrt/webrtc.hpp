// =============================================================================
// jrt/webrtc.hpp   WebRTC output: the parts a send-only server needs
// =============================================================================
// Browsers get the relay's H.264 over SRTP/UDP through RTCPeerConnection. The
// relay does as little WebRTC as it can get away with: ICE-lite (it only
// answers connectivity checks, so it needs a reachable address), a DTLS
// server, send-only video, and WHEP for signalling (POST an offer, get an
// answer back).
//
// WebSocket + WebCodecs is already 12 ms on a LAN, so why this? Packet loss.
// On TCP a lost segment holds up every frame behind it. Here a lost packet is
// requested again (NACK) while newer frames keep coming, and if it can't be
// fixed the browser asks for a keyframe (PLI).
//
// This header has no dependencies, and each piece can be tested from bytes:
//   stun    Binding request parsing with MESSAGE-INTEGRITY check, and the
//           success response (XOR-MAPPED-ADDRESS, integrity, fingerprint)
//   sdp     the facts needed from a browser's offer; the answer
//   Packetizer   H.264 access unit -> RTP (single NAL / FU-A, RFC 6184) with
//           the playout-delay extension asking the browser not to buffer
//   rtcp    sender report + CNAME out; NACK, PLI/FIR and receiver reports in
// DTLS and SRTP need a crypto library and live in webrtc_crypto.hpp.
//
// Left out: full ICE (no outbound checks, no TURN), congestion control (the
// relay can't change the encoder's bitrate anyway), RTX and FEC (resends reuse
// the original sequence number, which is fine when rtx isn't negotiated),
// audio, simulcast, IPv6 candidates.
// =============================================================================
#pragma once
#include <sys/socket.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jrt::rtc {

using Bytes = std::vector<uint8_t>;

std::array<uint8_t, 20> hmac_sha1(std::span<const uint8_t> key, std::span<const uint8_t> msg);
// n characters from the ICE alphabet, from the OS random source.
std::string random_token(size_t n);
// First byte classification of a datagram on the shared port (RFC 7983).
enum class Demux { Stun, Dtls, Rtp, Unknown };
Demux classify(const uint8_t* p, size_t n);

namespace stun {

struct Request {
    std::array<uint8_t, 12> txid{};
    std::string username;        // "<our ufrag>:<their ufrag>"
    bool use_candidate = false;
    bool has_integrity = false;
    size_t integrity_off = 0;    // offset of the MESSAGE-INTEGRITY attribute header
};
// A Binding request (RFC 5389). nullopt for anything else or a malformed message.
std::optional<Request> parse_binding_request(const uint8_t* p, size_t n);
// MESSAGE-INTEGRITY of `req` (as parsed from p) under the short-term key `password`.
bool integrity_ok(const uint8_t* p, size_t n, const Request& req, std::string_view password);
// Success response reflecting the sender's address.
Bytes binding_response(const Request& req, const sockaddr* from, std::string_view password);
// For tests and tools: a request as a browser would send it.
Bytes binding_request(const std::array<uint8_t, 12>& txid, std::string_view username, std::string_view password,
                      bool use_candidate);

}  // namespace stun

namespace sdp {

struct Offer {
    std::string ufrag, pwd, fingerprint;  // fingerprint: "AB:CD:..." (sha-256), upper case
    std::string video_mid;
    int pt = -1;                          // chosen H.264 payload type (packetization-mode=1)
    std::string fmtp;                     // its fmtp parameters, echoed in the answer
    int playout_delay_id = 0;             // extmap id of the playout-delay extension, 0 if not offered
    bool nack = false, pli = false;
    struct Section {
        std::string kind, proto, fmts, mid;
    };
    std::vector<Section> sections;        // every m= line, in order (each must be answered)
};
// `profile_idc`: prefer the offered H.264 payload type with this profile (0: constrained baseline).
// nullopt if the offer has no usable H.264 video section, ICE credentials or fingerprint.
std::optional<Offer> parse_offer(std::string_view sdp, int profile_idc = 0);

struct Local {
    std::string ufrag, pwd, fingerprint, ip;
    uint16_t port = 0;
    uint32_t ssrc = 0;
};
std::string answer(const Offer& o, const Local& l);

}  // namespace sdp

struct RtpOut {
    Bytes data;        // a complete RTP packet (header, extension, payload)
    uint16_t seq = 0;
};

class Packetizer {
   public:
    Packetizer(uint32_t ssrc, uint8_t pt, int playout_delay_id, size_t max_payload = 1160)
        : ssrc_(ssrc), pt_(pt), ext_id_(playout_delay_id), max_(max_payload) {}
    // Annex-B access unit -> packets; the marker bit is set on the last one. AUD and filler are dropped.
    std::vector<RtpOut> packetize(const uint8_t* au, size_t n, uint32_t rtp_ts);
    uint16_t next_seq() const { return seq_; }
    uint32_t packets() const { return packets_; }
    uint32_t octets() const { return octets_; }

   private:
    RtpOut packet(uint32_t ts, bool marker, std::span<const uint8_t> a, std::span<const uint8_t> b = {});
    uint32_t ssrc_;
    uint8_t pt_;
    int ext_id_;
    size_t max_;
    uint16_t seq_ = 1;
    uint32_t packets_ = 0, octets_ = 0;
};

namespace rtcp {

// Sender report + SDES CNAME, the compound packet every sender must emit.
Bytes sender_report(uint32_t ssrc, uint64_t ntp, uint32_t rtp_ts, uint32_t packets, uint32_t octets,
                    std::string_view cname);
// 32.32 NTP timestamp for a Unix time in ms.
uint64_t ntp_from_unix_ms(int64_t ms);

struct Feedback {
    std::vector<uint16_t> nacks;  // sequence numbers asked for again
    bool keyframe = false;        // PLI or FIR
    bool has_rr = false;
    uint8_t fraction_lost = 0;    // /256, since the previous report
    uint32_t jitter = 0;          // RTP timestamp units
    int32_t lost_total = 0;
};
// Everything of interest in a compound RTCP packet (already decrypted).
Feedback parse(const uint8_t* p, size_t n);

}  // namespace rtcp

}  // namespace jrt::rtc
