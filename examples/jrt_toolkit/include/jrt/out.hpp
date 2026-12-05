// =============================================================================
// jrt/out.hpp   building and writing OutItems (shared by every app)
// =============================================================================
// frame_item : wire header (+ WebSocket header when `ws`) as the prefix, the
//              shared payload untouched, so one received frame fans out to N
//              viewers with N tiny prefixes and zero payload copies.
// pong_item  : clock-sync reply whose t3 (and CRC) is stamped at the moment
//              its first byte is written, not when it was queued; otherwise
//              time spent behind a video frame would be misread as network
//              delay and bias the offset estimate.
// flush      : write as much of the queue as the socket takes (writev of
//              prefix + payload), never blocking.
// =============================================================================
#pragma once
#include <cstdint>

#include "jrt/send_queue.hpp"
#include "jrt/wire.hpp"

namespace jrt {

// h.len and h.crc must already describe `payload`.
OutItem frame_item(const wire::Header& h, SharedBytes payload, bool ws);
// Convenience: header + payload bytes, computes len/crc.
OutItem control_item(wire::Type type, const uint8_t* payload, size_t n, bool ws, int coalesce = 0);
OutItem pong_item(const wire::PingPayload& req, int64_t t2_ns, bool ws);
OutItem ping_item(uint32_t id, int64_t t1_ns, bool ws);
// Raw bytes (HTTP responses, WebSocket close/pong frames).
OutItem raw_item(const uint8_t* p, size_t n);

enum class FlushResult { Drained, WouldBlock, Error };
FlushResult flush(int fd, SendQueue& q);

}  // namespace jrt
