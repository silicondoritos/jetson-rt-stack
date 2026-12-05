// =============================================================================
// jrt/send_queue.hpp   per-connection send queue with drop-to-next-IDR policy
// =============================================================================
// THE latency policy of this repo, in one testable class. Every outbound
// connection (device -> relay, relay -> each viewer) owns one SendQueue.
//
// Live video must never queue unboundedly: once a link falls behind, frames
// already waiting are stale. But H.264 P-frames reference earlier frames, so
// dropping an arbitrary frame corrupts every picture until the next IDR. The
// policy is therefore GOP-granular:
//
//   * congestion = queued video bytes over max_bytes, item count over
//     max_items, or the oldest unsent video frame older than max_age_ns;
//   * on congestion, every UNSENT video frame is dropped and the queue enters
//     waiting_key: P-frames are discarded until an IDR arrives, which is
//     admitted with the Discont flag set so the receiver knows frames are gone;
//   * a frame already partially written to the socket is never dropped
//     (that would corrupt the byte stream framing).
//
// Worst-case staleness is therefore bounded by max_age plus one GOP, and a
// slow viewer only ever hurts itself: the relay keeps one queue per viewer.
//
// Control items (pong, stats, metadata, HTTP bytes) ride a separate lane that
// is never subject to the video policy and is sent first at the next item
// boundary, so clock-sync replies are not delayed behind video.
// =============================================================================
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace jrt {

using Bytes = std::vector<uint8_t>;
using SharedBytes = std::shared_ptr<const Bytes>;

struct OutItem {
    std::array<uint8_t, 96> prefix{};  // framing written before payload (WS hdr + wire hdr, ...)
    uint8_t prefix_len = 0;
    SharedBytes payload;               // shared across subscribers; may be null
    size_t sent = 0;                   // bytes of prefix+payload already written
    bool key = false;                  // video only: IDR access unit
    int64_t enq_ns = 0;
    int16_t flags_off = -1;            // offset of the wire flags field in prefix (-1: none)
    int16_t pong_t3_off = -1;          // offset of a Pong t3 field to stamp at send time
    int coalesce = 0;                  // control only: >0 replaces an unsent item with the same tag
    size_t size() const { return prefix_len + (payload ? payload->size() : 0); }
};

struct QueuePolicy {
    size_t max_bytes = 4u << 20;
    size_t max_items = 512;
    int64_t max_age_ns = 250'000'000;
};

struct QueueStats {
    uint64_t video_in = 0, video_dropped = 0, congestion_events = 0, bytes_sent = 0;
};

class SendQueue {
   public:
    explicit SendQueue(QueuePolicy p = {}) : pol_(p) {}

    // Control lane. Items with coalesce > 0 are "latest wins": an unsent item
    // with the same tag is replaced (stats, object overlays), so a slow
    // reader holds at most one of each instead of a growing backlog.
    void push_control(OutItem it);
    // Returns false if the frame was dropped by the policy.
    bool push_video(OutItem it, int64_t now_ns);

    // Item to write next (nullptr if empty). Once an item has sent > 0 it stays
    // the head until finished, whichever lane it came from.
    OutItem* head();
    // Account `n` written bytes against the head; pops it when complete.
    void advance(size_t n);

    bool empty() const { return ctl_.empty() && vid_.empty(); }
    size_t video_bytes() const { return vid_bytes_; }
    size_t video_items() const { return vid_.size(); }
    bool waiting_key() const { return waiting_key_; }
    const QueueStats& stats() const { return st_; }

   private:
    void congest();
    QueuePolicy pol_;
    std::deque<OutItem> ctl_, vid_;
    enum class Lane { None, Ctl, Vid } inflight_ = Lane::None;
    size_t vid_bytes_ = 0;
    bool waiting_key_ = false;
    bool pending_discont_ = false;
    QueueStats st_;
};

}  // namespace jrt
