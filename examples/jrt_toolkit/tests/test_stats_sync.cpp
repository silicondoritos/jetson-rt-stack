#include <cmath>
#include <random>

#include "jrt/clocksync.hpp"
#include "jrt/stats.hpp"
#include "jrt_test.hpp"

using namespace jrt;

JRT_TEST(window_percentiles_nearest_rank) {
    Window w;
    for (int i = 1; i <= 100; ++i) w.add(i);
    Summary s = w.summary();
    CHECK_EQ(s.n, size_t(100));
    CHECK_NEAR(s.min, 1, 0);
    CHECK_NEAR(s.max, 100, 0);
    CHECK_NEAR(s.p50, 50, 0);
    CHECK_NEAR(s.p95, 95, 0);
    CHECK_NEAR(s.p99, 99, 0);
    CHECK_NEAR(s.mean, 50.5, 1e-9);
}

JRT_TEST(window_keeps_most_recent) {
    Window w(10);
    for (int i = 0; i < 100; ++i) w.add(i);
    Summary s = w.summary();
    CHECK_EQ(s.n, size_t(10));
    CHECK_NEAR(s.min, 90, 0);
}

JRT_TEST(loghist_quantiles_within_resolution) {
    LogHist h;
    std::mt19937 rng(42);
    std::lognormal_distribution<double> dist(std::log(20.0), 0.5);
    Window exact(200000);
    for (int i = 0; i < 100000; ++i) {
        const double v = dist(rng);
        h.add(v);
        exact.add(v);
    }
    const Summary e = exact.summary(), a = h.summary();
    CHECK_NEAR(a.p50 / e.p50, 1.0, 0.03);
    CHECK_NEAR(a.p99 / e.p99, 1.0, 0.03);
    CHECK_NEAR(a.min, e.min, 1e-12);
    CHECK_NEAR(a.max, e.max, 1e-12);
    CHECK_NEAR(a.mean, e.mean, 1e-9);
}

JRT_TEST(jitter_rfc3550) {
    Jitter j;
    for (int i = 0; i < 100; ++i) j.add(i * 33.0, i * 33.0 + 10.0);  // constant transit
    CHECK_NEAR(j.value(), 0, 1e-12);
    Jitter k;
    for (int i = 0; i < 2000; ++i) k.add(i * 33.0, i * 33.0 + (i % 2 ? 14.0 : 10.0));
    CHECK_NEAR(k.value(), 4.0, 0.01);  // |D| is always 4 -> J converges to 4
}

JRT_TEST(rate_meter) {
    Rate r(1'000'000'000);
    for (int i = 0; i < 30; ++i) r.add(int64_t(i) * 33'333'333, 1000);
    const int64_t now = 29LL * 33'333'333;
    CHECK_NEAR(r.fps(now), 30, 0.5);
    CHECK_NEAR(r.kbps(now), 240, 5);
}

JRT_TEST(clocksync_recovers_offset_under_asymmetric_queueing) {
    // Remote clock = local + 5 s. Base one-way delay 2 ms each way; random
    // queueing (0..20 ms) added independently to each direction.
    ClockSync cs;
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> q(0, 20e6);
    const int64_t offset = 5'000'000'000LL;
    int64_t t = 1'000'000'000;
    for (int i = 0; i < 64; ++i) {
        const int64_t up = 2'000'000 + int64_t(i % 8 == 0 ? 0 : q(rng));
        const int64_t down = 2'000'000 + int64_t(i % 8 == 0 ? 0 : q(rng));
        const int64_t t1 = t;
        const int64_t t2 = t1 + up + offset;
        const int64_t t3 = t2 + 100'000;
        const int64_t t4 = t3 - offset + down;
        cs.add(t1, t2, t3, t4);
        t += 500'000'000;
    }
    CHECK(cs.valid());
    CHECK_NEAR(double(cs.offset_ns()), double(offset), 1e3);  // the clean samples win
    CHECK_NEAR(double(cs.rtt_ns()), 4e6, 1e3);
    CHECK_EQ(cs.to_local(offset + 123), 123);
}

JRT_TEST(clocksync_rejects_impossible_exchange) {
    ClockSync cs;
    cs.add(100, 50, 200, 120);  // remote held 150 ns but round trip was 20 ns
    CHECK(!cs.valid());
}
