#include "jrt/send_queue.hpp"

#include "jrt/bytes.hpp"
#include "jrt/wire.hpp"

namespace jrt {

void SendQueue::push_control(OutItem it) {
    if (it.coalesce > 0)
        for (OutItem& q : ctl_)
            if (q.coalesce == it.coalesce && q.sent == 0) {
                q = std::move(it);
                return;
            }
    ctl_.push_back(std::move(it));
}

void SendQueue::congest() {
    // Keep only a video item that is mid-write; everything else is stale.
    const bool keep_head = !vid_.empty() && vid_.front().sent > 0;
    const size_t keep = keep_head ? 1 : 0;
    while (vid_.size() > keep) {
        vid_bytes_ -= vid_.back().size();
        vid_.pop_back();
        ++st_.video_dropped;
    }
    ++st_.congestion_events;
    waiting_key_ = true;
    pending_discont_ = true;
}

bool SendQueue::push_video(OutItem it, int64_t now_ns) {
    ++st_.video_in;
    if (waiting_key_ && !it.key) {
        ++st_.video_dropped;
        return false;
    }
    // Oldest frame that has not started sending.
    const OutItem* oldest = nullptr;
    for (const OutItem& q : vid_)
        if (q.sent == 0) {
            oldest = &q;
            break;
        }
    const bool too_old = oldest && now_ns - oldest->enq_ns > pol_.max_age_ns;
    const bool too_big = vid_bytes_ + it.size() > pol_.max_bytes;
    const bool too_many = vid_.size() + 1 > pol_.max_items;
    if (too_old || too_big || too_many) {
        congest();
        if (!it.key) {
            ++st_.video_dropped;
            return false;
        }
    }
    if (it.key) waiting_key_ = false;
    if (pending_discont_ && it.flags_off >= 0 && size_t(it.flags_off) + 2 <= it.prefix_len) {
        uint8_t* f = it.prefix.data() + it.flags_off;
        put_u16(f, uint16_t(get_u16(f) | wire::flag::Discont));
    }
    pending_discont_ = false;
    it.enq_ns = now_ns;
    vid_bytes_ += it.size();
    vid_.push_back(std::move(it));
    return true;
}

OutItem* SendQueue::head() {
    // An item already partially written must finish first (byte-stream framing).
    if (!ctl_.empty() && ctl_.front().sent > 0) {
        inflight_ = Lane::Ctl;
        return &ctl_.front();
    }
    if (!vid_.empty() && vid_.front().sent > 0) {
        inflight_ = Lane::Vid;
        return &vid_.front();
    }
    if (!ctl_.empty()) {
        inflight_ = Lane::Ctl;
        return &ctl_.front();
    }
    if (!vid_.empty()) {
        inflight_ = Lane::Vid;
        return &vid_.front();
    }
    inflight_ = Lane::None;
    return nullptr;
}

void SendQueue::advance(size_t n) {
    OutItem* h = head();
    if (!h) return;
    h->sent += n;
    st_.bytes_sent += n;
    if (h->sent < h->size()) return;
    if (inflight_ == Lane::Ctl) {
        ctl_.pop_front();
    } else {
        vid_bytes_ -= h->size();
        vid_.pop_front();
    }
    inflight_ = Lane::None;
}

}  // namespace jrt
