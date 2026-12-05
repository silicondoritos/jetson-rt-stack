#include "jrt/clocksync.hpp"

namespace jrt {

void ClockSync::add(int64_t t1, int64_t t2, int64_t t3, int64_t t4) {
    const int64_t delay = (t4 - t1) - (t3 - t2);
    if (delay < 0) return;  // impossible exchange (clock stepped / bad stamps)
    const int64_t offset = ((t2 - t1) + (t3 - t4)) / 2;
    w_[next_] = {offset, delay};
    next_ = (next_ + 1) % kWindow;
    if (n_ < kWindow) ++n_;
    size_t best = 0;
    for (size_t i = 1; i < n_; ++i)
        if (w_[i].delay < w_[best].delay) best = i;
    best_offset_ = w_[best].offset;
    best_delay_ = w_[best].delay;
}

}  // namespace jrt
