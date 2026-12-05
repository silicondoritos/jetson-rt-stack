#include "jrt/poller.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#include <sys/event.h>
#include <sys/time.h>
#endif

namespace jrt {

#if defined(__linux__)

Poller::Poller() : fd_(epoll_create1(EPOLL_CLOEXEC)) {}
Poller::~Poller() {
    if (fd_ >= 0) close(fd_);
}

namespace {
uint32_t mask(bool r, bool w) { return (r ? uint32_t(EPOLLIN) : 0u) | (w ? uint32_t(EPOLLOUT) : 0u); }
}  // namespace

bool Poller::add(int fd, bool r, bool w) {
    epoll_event ev{};
    ev.events = mask(r, w);
    ev.data.fd = fd;
    return epoll_ctl(fd_, EPOLL_CTL_ADD, fd, &ev) == 0;
}

bool Poller::modify(int fd, bool r, bool w) {
    epoll_event ev{};
    ev.events = mask(r, w);
    ev.data.fd = fd;
    return epoll_ctl(fd_, EPOLL_CTL_MOD, fd, &ev) == 0;
}

void Poller::remove(int fd) { epoll_ctl(fd_, EPOLL_CTL_DEL, fd, nullptr); }

int Poller::wait(std::span<PollEvent> out, int timeout_ms) {
    epoll_event evs[128];
    const int cap = int(std::min<size_t>(out.size(), std::size(evs)));
    const int n = epoll_wait(fd_, evs, cap, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; ++i) {
        const uint32_t e = evs[i].events;
        out[size_t(i)] = {evs[i].data.fd, (e & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) != 0, (e & EPOLLOUT) != 0,
                          (e & EPOLLERR) != 0};
    }
    return n;
}

Waker::Waker() { rfd_ = wfd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); }
Waker::~Waker() {
    if (rfd_ >= 0) close(rfd_);
}

void Waker::wake() {
    if (pending_.exchange(true, std::memory_order_acq_rel)) return;  // a wake is already on its way
    const uint64_t one = 1;
    (void)!write(wfd_, &one, sizeof one);
}

void Waker::drain() {
    // Clear the flag BEFORE reading, with an RMW: a wake() that found the flag
    // already set (and so skipped its write) did its own RMW earlier in the
    // flag's modification order, so this exchange synchronizes with it and the
    // loop's next inbox drain sees everything that thread pushed. A wake() after
    // this exchange sees false and writes again: no completion is left unseen.
    pending_.exchange(false, std::memory_order_acq_rel);
    uint64_t v;
    (void)!read(rfd_, &v, sizeof v);
}

#else  // kqueue (macOS, *BSD)

Poller::Poller() : fd_(kqueue()) {
    if (fd_ >= 0) fcntl(fd_, F_SETFD, FD_CLOEXEC);
}
Poller::~Poller() {
    if (fd_ >= 0) close(fd_);
}

bool Poller::apply(int fd, Interest want) {
    Interest& have = interest_[fd];
    struct kevent ch[2];
    int n = 0;
    if (want.read != have.read)
        EV_SET(&ch[n++], uintptr_t(fd), EVFILT_READ, want.read ? EV_ADD : EV_DELETE, 0, 0, nullptr);
    if (want.write != have.write)
        EV_SET(&ch[n++], uintptr_t(fd), EVFILT_WRITE, want.write ? EV_ADD : EV_DELETE, 0, 0, nullptr);
    if (n && kevent(fd_, ch, n, nullptr, 0, nullptr) != 0) return false;
    have = want;
    return true;
}

bool Poller::add(int fd, bool r, bool w) {
    interest_[fd] = {};
    return apply(fd, {r, w});
}
bool Poller::modify(int fd, bool r, bool w) { return apply(fd, {r, w}); }
void Poller::remove(int fd) {
    apply(fd, {});  // closing the fd would drop the filters too; be explicit anyway
    interest_.erase(fd);
}

int Poller::wait(std::span<PollEvent> out, int timeout_ms) {
    struct kevent evs[128];
    const int cap = int(std::min<size_t>(out.size(), std::size(evs)));
    timespec ts{timeout_ms / 1000, long(timeout_ms % 1000) * 1'000'000};
    const int n = kevent(fd_, nullptr, 0, evs, cap, timeout_ms < 0 ? nullptr : &ts);
    if (n < 0) return errno == EINTR ? 0 : -1;
    // kqueue reports read and write readiness of one fd as two events; merge them
    // so callers see one PollEvent per fd, as with epoll.
    int m = 0;
    for (int i = 0; i < n; ++i) {
        const int fd = int(evs[i].ident);
        int j = 0;
        while (j < m && out[size_t(j)].fd != fd) ++j;
        if (j == m) out[size_t(m++)] = {fd, false, false, false};
        PollEvent& e = out[size_t(j)];
        if (evs[i].filter == EVFILT_READ) e.readable = true;
        if (evs[i].filter == EVFILT_WRITE) e.writable = true;
        if (evs[i].flags & EV_ERROR) e.error = true;
        if (evs[i].flags & EV_EOF) e.readable = true;  // let read() report EOF / the error
    }
    return m;
}

Waker::Waker() {
    int p[2];
    if (pipe(p) == 0) {
        for (int fd : p) {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
            fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        rfd_ = p[0];
        wfd_ = p[1];
    }
}
Waker::~Waker() {
    if (rfd_ >= 0) close(rfd_);
    if (wfd_ >= 0) close(wfd_);
}

void Waker::wake() {
    if (pending_.exchange(true, std::memory_order_acq_rel)) return;
    const char b = 1;
    (void)!write(wfd_, &b, 1);
}

void Waker::drain() {
    pending_.exchange(false, std::memory_order_acq_rel);  // see the Linux drain() above
    char buf[64];
    while (read(rfd_, buf, sizeof buf) > 0) {
    }
}

#endif

}  // namespace jrt
