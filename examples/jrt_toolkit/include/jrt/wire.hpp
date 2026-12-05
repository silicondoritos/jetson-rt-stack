// =============================================================================
// jrt/wire.hpp   JRT1 framing: one header format for every hop
// =============================================================================
// Device -> relay (TCP), relay -> subscriber (TCP), and relay -> browser (one
// WebSocket binary message per frame) all carry the same 40-byte header, so a
// frame can be traced end to end without re-encoding. Full field-by-field
// spec: docs/JRT_PROTOCOL.md (repo root).
//
//   off size field      notes
//     0   4  magic      'JRT1' (0x4A525431)
//     4   1  version    1
//     5   1  type       Type below
//     6   2  flags      flag:: bits below
//     8   4  seq        sender sequence number (video: per access unit)
//    12   4  len        payload length in bytes (<= kMaxPayload)
//    16   8  src_ns     sender CLOCK_MONOTONIC when the frame left the encoder
//    24   8  relay_ns   relay CLOCK_MONOTONIC on receipt (0 from the sender)
//    32   4  uplink_us  relay's estimate of sender->relay one-way delay; -1 unknown
//    36   4  crc        CRC-32 of the payload (header excluded, so the relay can
//                       stamp relay_ns/uplink_us/flags without re-hashing)
//
// All integers big-endian. The Reader never resynchronizes: over a byte stream
// a bad magic means a bug or a foreign client, and the right answer is to drop
// the connection.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace jrt::wire {

inline constexpr uint32_t kMagic = 0x4A525431u;
inline constexpr uint8_t kVersion = 1;
inline constexpr size_t kHeaderSize = 40;
inline constexpr uint32_t kMaxPayload = 16u << 20;
inline constexpr size_t kPingSize = 28;

enum class Type : uint8_t {
    Video = 1,    // one H.264 access unit, Annex-B, 4-byte start codes
    Meta = 2,     // UTF-8 JSON stream description ({"codec":"avc1.640028",...})
    Ping = 3,     // clock-sync request (PingPayload)
    Pong = 4,     // clock-sync reply (PingPayload with t2/t3 filled)
    Hello = 5,    // first frame when the relay requires a token; payload = token
    Stats = 6,    // relay -> subscriber UTF-8 JSON stats
    Objects = 7,  // UTF-8 JSON per-frame object list (docs/JRT_PROTOCOL.md#objects)
    Open = 8,     // first frame of a connection: {"stream":"cam1","token":"..."} (UTF-8 JSON)
    Cmaf = 9,     // relay -> MSE viewer: one access unit as an fMP4 fragment (moof + mdat);
                  // Key frames carry the init segment (ftyp + moov) in front, so every
                  // IDR is a complete MSE append on its own. Same flags/timestamps as Video.
};
inline constexpr uint8_t kMaxType = uint8_t(Type::Cmaf);

namespace flag {
inline constexpr uint16_t Key = 1u << 0;      // access unit contains an IDR slice
inline constexpr uint16_t Config = 1u << 1;   // access unit carries SPS + PPS
inline constexpr uint16_t Discont = 1u << 2;  // frames were dropped before this one
inline constexpr uint16_t Catchup = 1u << 3;  // replayed from the relay GOP cache
}  // namespace flag

inline constexpr size_t kFlagsOffset = 6;

struct Header {
    Type type = Type::Video;
    uint16_t flags = 0;
    uint32_t seq = 0;
    uint32_t len = 0;
    int64_t src_ns = 0;
    int64_t relay_ns = 0;
    int32_t uplink_us = -1;
    uint32_t crc = 0;
};

enum class Status { Ok, NeedMore, BadMagic, BadVersion, BadType, TooLarge, BadCrc };
const char* to_string(Status s);

void encode(const Header& h, uint8_t* out);  // writes kHeaderSize bytes
Status decode(const uint8_t* p, size_t n, Header& h);

struct Frame {
    Header h;
    std::vector<uint8_t> payload;
};

// Build a complete frame (header + payload); fills h.len and h.crc.
std::vector<uint8_t> make_frame(Header h, const uint8_t* payload, size_t n);

// Incremental stream decoder: feed() arbitrary chunks, next() pops whole frames.
class Reader {
   public:
    explicit Reader(bool verify_crc = true) : verify_(verify_crc) {}
    void feed(const uint8_t* p, size_t n);
    // Ok: `out` holds a frame. NeedMore: wait for bytes. Anything else is fatal.
    Status next(Frame& out);
    size_t buffered() const { return buf_.size() - off_; }

   private:
    std::vector<uint8_t> buf_;
    size_t off_ = 0;
    bool verify_;
};

// NTP-style four-timestamp exchange. Requester fills id + t1 and sends Ping;
// responder copies the payload, stamps t2 (receive) and t3 (transmit), sends Pong.
struct PingPayload {
    uint32_t id = 0;
    int64_t t1 = 0, t2 = 0, t3 = 0;
};
inline constexpr size_t kPingT3Offset = 20;  // byte offset of t3 inside the payload
void encode_ping(const PingPayload& p, uint8_t* out);  // writes kPingSize bytes
bool decode_ping(const uint8_t* p, size_t n, PingPayload& out);

}  // namespace jrt::wire
