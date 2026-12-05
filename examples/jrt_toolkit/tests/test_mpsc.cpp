// BoundedMpsc and Waker: ordering, capacity, lifetime, and a multi-producer
// stress run that is also the TSan target (ctest -L tsan, make tsan).
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "jrt/mpsc.hpp"
#include "jrt/poller.hpp"
#include "jrt_test.hpp"

using namespace jrt;

JRT_TEST(mpsc_fifo_and_full) {
    BoundedMpsc<int> q(4);
    CHECK_EQ(q.capacity(), size_t(4));
    for (int i = 0; i < 4; ++i) CHECK(q.try_push(i));
    int extra = 99;
    CHECK(!q.try_push(extra));  // full: refused, value untouched
    CHECK_EQ(extra, 99);
    for (int i = 0; i < 4; ++i) {
        auto v = q.try_pop();
        CHECK(v.has_value() && *v == i);
    }
    CHECK(!q.try_pop());
}

JRT_TEST(mpsc_capacity_rounds_up_to_power_of_two) {
    BoundedMpsc<int> q(5);
    CHECK_EQ(q.capacity(), size_t(8));
}

JRT_TEST(mpsc_wraps_many_laps) {
    BoundedMpsc<int> q(8);
    int next_out = 0;
    for (int i = 0; i < 10'000; ++i) {
        CHECK(q.try_push(i));
        if (i % 3 == 2)
            while (auto v = q.try_pop()) {
                if (*v != next_out) CHECK_EQ(*v, next_out);
                ++next_out;
            }
    }
    while (auto v = q.try_pop()) CHECK_EQ(*v, next_out++);
    CHECK_EQ(next_out, 10'000);
}

JRT_TEST(mpsc_move_only_values_and_destructor_drains) {
    auto alive = std::make_shared<int>(0);
    struct Probe {
        std::shared_ptr<int> n;
        explicit Probe(std::shared_ptr<int> c) : n(std::move(c)) { ++*n; }
        Probe(Probe&& o) noexcept : n(o.n) { ++*n; }
        Probe(const Probe&) = delete;
        ~Probe() { --*n; }
    };
    {
        BoundedMpsc<std::unique_ptr<Probe>> q(4);
        CHECK(q.try_push(std::make_unique<Probe>(alive)));
        CHECK(q.try_push(std::make_unique<Probe>(alive)));
        CHECK_EQ(*alive, 2);
        auto v = q.try_pop();
        CHECK(v && *v);
        v.reset();
        CHECK_EQ(*alive, 1);
    }
    CHECK_EQ(*alive, 0);  // the queue destroyed what it still held
}

// P producers, one consumer: nothing lost, nothing duplicated, and each
// producer's items arrive in the order it pushed them.
JRT_TEST(mpsc_stress_multi_producer) {
    constexpr int P = 4, N = 100'000;
    BoundedMpsc<uint64_t> q(256);
    std::atomic<int> ready{0};
    std::vector<std::thread> prod;
    std::atomic<uint64_t> full_spins{0};
    for (int p = 0; p < P; ++p)
        prod.emplace_back([&, p] {
            ready.fetch_add(1);
            while (ready.load() < P) {
            }
            for (uint64_t i = 0; i < N; ++i) {
                uint64_t v = (uint64_t(p) << 32) | i;
                while (!q.try_push(v)) {
                    full_spins.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::yield();
                }
            }
        });
    std::vector<uint64_t> next(P, 0);
    bool order_ok = true;
    uint64_t got = 0;
    std::thread closer([&] {
        for (auto& t : prod) t.join();
        q.close();
    });
    while (auto v = q.pop_wait()) {
        const size_t p = size_t(*v >> 32);
        const uint64_t i = *v & 0xFFFFFFFFu;
        if (p >= size_t(P) || i != next[p]) order_ok = false;
        else ++next[p];
        ++got;
    }
    closer.join();
    CHECK(order_ok);
    CHECK_EQ(got, uint64_t(P) * N);
    for (int p = 0; p < P; ++p) CHECK_EQ(next[size_t(p)], uint64_t(N));
}

// The consumer really sleeps (no spinning) and a single push wakes it.
JRT_TEST(mpsc_pop_wait_wakes_on_push_and_close) {
    BoundedMpsc<int> q(8);
    std::atomic<int> got{-1};
    std::thread c([&] {
        auto v = q.pop_wait();
        got.store(v ? *v : -2);
        auto end = q.pop_wait();  // returns only after close()
        if (end) got.store(-3);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK_EQ(got.load(), -1);
    CHECK(q.try_push(7));
    for (int i = 0; i < 200 && got.load() == -1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK_EQ(got.load(), 7);
    q.close();
    c.join();
    CHECK_EQ(got.load(), 7);
}

JRT_TEST(waker_wakes_poller_and_coalesces) {
    Poller p;
    Waker w;
    CHECK(p.ok());
    CHECK(p.add(w.fd(), true, false));
    PollEvent ev[4];
    CHECK_EQ(p.wait(ev, 0), 0);
    std::thread t([&] {
        for (int i = 0; i < 100; ++i) w.wake();
    });
    t.join();
    int n = p.wait(ev, 1000);
    CHECK_EQ(n, 1);
    CHECK(ev[0].fd == w.fd() && ev[0].readable);
    w.drain();
    CHECK_EQ(p.wait(ev, 0), 0);  // 100 wakes, one drain, nothing left
    w.wake();
    CHECK_EQ(p.wait(ev, 1000), 1);
    w.drain();
}
