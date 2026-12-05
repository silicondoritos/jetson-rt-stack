// =============================================================================
// jrt/mpsc.hpp   bounded lock-free multi-producer / single-consumer queue
// =============================================================================
// The hand-off between the real-time network loop and everything slow (disk
// writes, file reads, retention sweeps). Requirements that rule out a mutex +
// std::deque:
//   * a producer on the network loop must never block or allocate: a full
//     queue is reported (try_push returns false) and the caller applies its own
//     drop policy, exactly like a full socket;
//   * the consumer may sleep when idle, but a producer pays for a wakeup only
//     when the consumer is actually asleep, not on every push.
//
// Algorithm: Dmitry Vyukov's bounded queue. A power-of-two ring of cells, each
// with a sequence number that says whose turn the cell is:
//   cell.seq == pos            free for the producer that claims position pos
//   cell.seq == pos + 1        holds the value written at pos, ready to pop
//   cell.seq == pos + capacity freed by the consumer for the next lap
// Producers claim a position with one CAS on `tail_`, write the value, then
// publish it with a release store to cell.seq. The consumer acquires cell.seq,
// so the value's construction happens-before its read; the CAS needs no
// ordering of its own because the cell's sequence number carries it. Producers
// never wait on each other: a producer that is preempted between claiming and
// publishing delays only the consumer, at that one cell.
//
// Sleeping consumer (pop_wait): an event count. The consumer announces
// `sleeping_` and re-checks the queue; a producer publishes and then checks
// `sleeping_`. Each side's store and the other side's load are separated by a
// seq_cst fence (the store-buffer / Dekker pattern), so at least one of them
// sees the other: either the consumer finds the value, or the producer sees
// the flag and bumps `epoch_` (C++20 atomic wait/notify, a futex on Linux).
// =============================================================================
#pragma once
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <utility>

namespace jrt {

template <class T>
class BoundedMpsc {
   public:
    explicit BoundedMpsc(size_t capacity)
        : cap_(std::bit_ceil(capacity < 2 ? size_t(2) : capacity)), mask_(cap_ - 1),
          cells_(std::make_unique<Cell[]>(cap_)) {
        for (size_t i = 0; i < cap_; ++i) cells_[i].seq.store(i, std::memory_order_relaxed);
    }
    ~BoundedMpsc() {
        while (try_pop()) {
        }
    }
    BoundedMpsc(const BoundedMpsc&) = delete;
    BoundedMpsc& operator=(const BoundedMpsc&) = delete;

    size_t capacity() const { return cap_; }

    // Any thread. Never blocks; false when full (value left untouched).
    bool try_push(T& v) { return emplace_impl(v); }
    bool try_push(T&& v) { return emplace_impl(v); }

    // Consumer thread only.
    std::optional<T> try_pop() {
        Cell& c = cells_[head_ & mask_];
        if (c.seq.load(std::memory_order_acquire) != head_ + 1) return std::nullopt;
        T* p = std::launder(reinterpret_cast<T*>(c.storage));
        std::optional<T> out(std::move(*p));
        std::destroy_at(p);
        c.seq.store(head_ + cap_, std::memory_order_release);  // hand the cell to the next lap
        ++head_;
        head_snapshot_.store(head_, std::memory_order_relaxed);
        return out;
    }

    // Consumer thread only. Blocks until a value arrives or close() is called;
    // nullopt only once the queue is closed AND empty.
    std::optional<T> pop_wait() {
        for (;;) {
            const uint32_t e = epoch_.load(std::memory_order_acquire);
            if (auto v = try_pop()) return v;
            if (closed_.load(std::memory_order_acquire)) return try_pop();
            sleeping_.store(true, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (auto v = try_pop()) {
                sleeping_.store(false, std::memory_order_relaxed);
                return v;
            }
            if (closed_.load(std::memory_order_acquire)) {
                sleeping_.store(false, std::memory_order_relaxed);
                return try_pop();
            }
            epoch_.wait(e, std::memory_order_acquire);
            sleeping_.store(false, std::memory_order_relaxed);
        }
    }

    // Any thread: wake the consumer for good; pushes after close() still work
    // and are drained by pop_wait() before it reports the end.
    void close() {
        closed_.store(true, std::memory_order_release);
        epoch_.fetch_add(1, std::memory_order_release);
        epoch_.notify_all();
    }

    // Approximate (racy by nature); for stats and tests.
    size_t size_approx() const {
        const size_t t = tail_.load(std::memory_order_relaxed);
        const size_t h = head_snapshot_.load(std::memory_order_relaxed);
        return t >= h ? t - h : 0;
    }

   private:
    struct alignas(64) Cell {  // one cache line per cell: producers on neighbouring cells do not false-share
        std::atomic<size_t> seq{0};
        alignas(T) unsigned char storage[sizeof(T)];
    };

    template <class U>
    bool emplace_impl(U& v) {
        size_t pos = tail_.load(std::memory_order_relaxed);
        Cell* c;
        for (;;) {
            c = &cells_[pos & mask_];
            const size_t seq = c->seq.load(std::memory_order_acquire);
            const auto dif = static_cast<std::ptrdiff_t>(seq - pos);
            if (dif == 0) {
                if (tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) break;
            } else if (dif < 0) {
                return false;  // the consumer has not freed this cell yet: full
            } else {
                pos = tail_.load(std::memory_order_relaxed);  // another producer took it
            }
        }
        std::construct_at(reinterpret_cast<T*>(c->storage), std::move(v));
        c->seq.store(pos + 1, std::memory_order_release);  // publish
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (sleeping_.load(std::memory_order_relaxed)) {
            epoch_.fetch_add(1, std::memory_order_release);
            epoch_.notify_one();
        }
        return true;
    }

    const size_t cap_, mask_;
    std::unique_ptr<Cell[]> cells_;
    alignas(64) std::atomic<size_t> tail_{0};  // producers
    alignas(64) size_t head_ = 0;              // consumer only
    std::atomic<size_t> head_snapshot_{0};
    alignas(64) std::atomic<uint32_t> epoch_{0};
    std::atomic<bool> sleeping_{false};
    std::atomic<bool> closed_{false};
};

}  // namespace jrt
