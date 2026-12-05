// =============================================================================
// jrt/clock.hpp   the two clocks this repo uses, and nothing else
// =============================================================================
// mono_ns(): CLOCK_MONOTONIC. Every latency timestamp on the wire is in the
//            sender's monotonic domain; hosts are bridged by ClockSync
//            (clocksync.hpp), never by assuming synchronized wall clocks.
// wall_ms(): CLOCK_REALTIME in ms. Used ONLY by the visual stamp (stamp.hpp),
//            whose encoder and decoder must run on the same host (or the same
//            browser), where the wall clock is shared by construction.
// =============================================================================
#pragma once
#include <cstdint>
#include <ctime>

namespace jrt {

inline int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

inline int64_t wall_ms() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return int64_t(ts.tv_sec) * 1000LL + ts.tv_nsec / 1'000'000;
}

}  // namespace jrt
