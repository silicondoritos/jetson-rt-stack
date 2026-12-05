// =============================================================================
// jrt/clocksync.hpp   NTP-style offset estimation between two monotonic clocks
// =============================================================================
// Per-hop latency (device->relay, relay->viewer) needs the two ends' clocks on
// a common axis. Instead of trusting NTP/PTP on every box, each link runs its
// own four-timestamp exchange (RFC 5905 s8):
//
//   offset = ((t2 - t1) + (t3 - t4)) / 2     (remote minus local)
//   delay  = (t4 - t1) - (t3 - t2)           (round trip minus remote hold)
//
// The offset error is bounded by half the path ASYMMETRY of that exchange, and
// queueing inflates asymmetry, so (like NTP's clock filter) the estimate is
// taken from the minimum-delay sample in a sliding window: the exchange that
// saw the least queueing is the one closest to symmetric.
// =============================================================================
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace jrt {

class ClockSync {
   public:
    static constexpr size_t kWindow = 16;
    void add(int64_t t1, int64_t t2, int64_t t3, int64_t t4);
    bool valid() const { return n_ > 0; }
    int64_t offset_ns() const { return best_offset_; }  // remote - local
    int64_t rtt_ns() const { return best_delay_; }
    // Remote timestamp -> local clock domain.
    int64_t to_local(int64_t remote_ns) const { return remote_ns - best_offset_; }
    size_t samples() const { return n_; }

   private:
    struct S {
        int64_t offset, delay;
    };
    std::array<S, kWindow> w_{};
    size_t n_ = 0, next_ = 0;
    int64_t best_offset_ = 0, best_delay_ = 0;
};

}  // namespace jrt
