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
#include <cerrno>
#include <cstdint>
#include <ctime>

namespace jrt {

inline int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

// Sleep until mono_ns() >= t. Absolute on Linux (no drift from wakeup
// latency accumulating); elsewhere a relative sleep recomputed each call.
inline void sleep_until_mono_ns(int64_t t) {
#if defined(__linux__)
    const timespec ts{time_t(t / 1'000'000'000), long(t % 1'000'000'000)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
#else
    for (int64_t d = t - mono_ns(); d > 0; d = t - mono_ns()) {
        const timespec ts{time_t(d / 1'000'000'000), long(d % 1'000'000'000)};
        nanosleep(&ts, nullptr);
    }
#endif
}

inline int64_t wall_ms() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return int64_t(ts.tv_sec) * 1000LL + ts.tv_nsec / 1'000'000;
}

}  // namespace jrt
