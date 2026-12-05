// =============================================================================
// jrt/poller.hpp   level-triggered readiness loop: epoll on Linux, kqueue on BSD/macOS
// =============================================================================
// The relay's whole network side is one thread around one Poller. Keeping the
// OS interface this small (add / modify / remove / wait, level-triggered,
// read + write interest per fd) is what lets the same relay run on the Jetson
// (epoll) and on a developer's Mac (kqueue) with identical behaviour.
//
// Waker: the one way another thread may poke a loop. Worker threads never touch
// sockets or loop state; they push a completion onto the loop's lock-free
// inbox (mpsc.hpp) and then wake() it. On Linux this is an eventfd, elsewhere
// a non-blocking self-pipe. Wakes coalesce: many wake() calls before the loop
// drains cost one wakeup.
// =============================================================================
#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <unordered_map>

namespace jrt {

struct PollEvent {
    int fd = -1;
    bool readable = false, writable = false, error = false;
};

class Poller {
   public:
    Poller();
    ~Poller();
    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    bool ok() const { return fd_ >= 0; }
    bool add(int fd, bool want_read, bool want_write);
    bool modify(int fd, bool want_read, bool want_write);
    void remove(int fd);
    // Fills `out` with ready fds; returns how many (0 on timeout, -1 on error other than EINTR).
    int wait(std::span<PollEvent> out, int timeout_ms);

   private:
    int fd_ = -1;
#if !defined(__linux__)
    // kqueue registers read and write as separate filters; remember what each
    // fd has so modify() only sends the difference.
    struct Interest {
        bool read = false, write = false;
    };
    bool apply(int fd, Interest want);
    std::unordered_map<int, Interest> interest_;
#endif
};

class Waker {
   public:
    Waker();
    ~Waker();
    Waker(const Waker&) = delete;
    Waker& operator=(const Waker&) = delete;

    int fd() const { return rfd_; }  // register for read interest on the loop's Poller
    void wake();                     // any thread; async-signal-safe
    void drain();                    // loop thread, when fd() is readable

   private:
    int rfd_ = -1, wfd_ = -1;
    std::atomic<bool> pending_{false};
};

}  // namespace jrt
