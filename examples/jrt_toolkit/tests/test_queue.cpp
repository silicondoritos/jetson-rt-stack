#include <memory>

#include "jrt/bytes.hpp"
#include "jrt/gop_cache.hpp"
#include "jrt/send_queue.hpp"
#include "jrt/wire.hpp"
#include "jrt_test.hpp"

using namespace jrt;

namespace {

OutItem video(bool key, size_t bytes) {
    OutItem it;
    wire::Header h;
    h.flags = key ? wire::flag::Key : 0;
    wire::encode(h, it.prefix.data());
    it.prefix_len = wire::kHeaderSize;
    it.flags_off = int16_t(wire::kFlagsOffset);
    it.key = key;
    it.payload = std::make_shared<const Bytes>(bytes, 0xAB);
    return it;
}

uint16_t flags_of(const OutItem* it) { return get_u16(it->prefix.data() + wire::kFlagsOffset); }

constexpr int64_t ms = 1'000'000;

}  // namespace

JRT_TEST(queue_normal_flow_is_fifo) {
    SendQueue q;
    CHECK(q.push_video(video(true, 100), 0));
    CHECK(q.push_video(video(false, 50), 1));
    CHECK_EQ(q.video_items(), size_t(2));
    OutItem* h = q.head();
    CHECK(h && h->key);
    q.advance(h->size());
    h = q.head();
    CHECK(h && !h->key);
    q.advance(h->size());
    CHECK(q.empty());
    CHECK_EQ(q.stats().video_dropped, 0u);
}

JRT_TEST(queue_congestion_drops_to_next_idr_with_discont) {
    QueuePolicy p;
    p.max_bytes = 1000;
    SendQueue q(p);
    CHECK(q.push_video(video(true, 400), 0));
    CHECK(q.push_video(video(false, 400), 1));
    CHECK(!q.push_video(video(false, 400), 2));  // over budget: congestion
    CHECK(q.waiting_key());
    CHECK_EQ(q.video_items(), size_t(0));        // nothing was in flight: all stale
    CHECK(!q.push_video(video(false, 10), 3));   // P-frames refused until an IDR
    CHECK(q.push_video(video(true, 400), 4));
    CHECK(!q.waiting_key());
    OutItem* h = q.head();
    CHECK(h && h->key);
    CHECK(flags_of(h) & wire::flag::Discont);
    CHECK_EQ(q.stats().video_dropped, 4u);
    CHECK_EQ(q.stats().congestion_events, 1u);
    // the flag is applied once, not to every later frame
    q.advance(h->size());
    CHECK(q.push_video(video(false, 10), 5));
    CHECK(!(flags_of(q.head()) & wire::flag::Discont));
}

JRT_TEST(queue_never_drops_partially_sent_head) {
    QueuePolicy p;
    p.max_bytes = 1000;
    SendQueue q(p);
    q.push_video(video(true, 600), 0);
    OutItem* h = q.head();
    q.advance(100);  // mid-write
    CHECK(q.push_video(video(false, 300), 1));
    CHECK(!q.push_video(video(false, 300), 2));  // congestion
    CHECK_EQ(q.video_items(), size_t(1));       // the in-flight IDR survives
    h = q.head();
    CHECK(h && h->key && h->sent == 100);
    q.advance(h->size() - 100);
    CHECK(q.empty());
}

JRT_TEST(queue_age_triggers_congestion) {
    QueuePolicy p;
    p.max_age_ns = 100 * ms;
    SendQueue q(p);
    q.push_video(video(true, 10), 0);
    q.push_video(video(false, 10), 50 * ms);
    CHECK(q.push_video(video(false, 10), 90 * ms));
    CHECK(!q.push_video(video(false, 10), 150 * ms));  // oldest unsent is 150 ms old
    CHECK(q.waiting_key());
}

JRT_TEST(queue_control_lane_first_and_coalesced) {
    SendQueue q;
    q.push_video(video(true, 100), 0);
    OutItem stats1, stats2, pong;
    stats1.prefix_len = 1;
    stats1.prefix[0] = 1;
    stats1.coalesce = 7;
    stats2 = stats1;
    stats2.prefix[0] = 2;
    pong.prefix_len = 1;
    pong.prefix[0] = 9;
    q.push_control(stats1);
    q.push_control(pong);
    q.push_control(stats2);  // replaces stats1 in place
    OutItem* h = q.head();
    CHECK(h && h->prefix[0] == 2);
    q.advance(1);
    h = q.head();
    CHECK(h && h->prefix[0] == 9);
    q.advance(1);
    h = q.head();
    CHECK(h && h->key);
}

JRT_TEST(queue_control_waits_for_inflight_video) {
    SendQueue q;
    q.push_video(video(true, 100), 0);
    q.head();
    q.advance(10);  // video mid-write
    OutItem c;
    c.prefix_len = 1;
    q.push_control(c);
    OutItem* h = q.head();
    CHECK(h && h->key);  // must finish the frame first
    q.advance(h->size() - 10);
    h = q.head();
    CHECK(h && !h->key && h->prefix_len == 1);
}

JRT_TEST(gop_cache_tracks_current_gop) {
    GopCache c(10'000);
    wire::Header k, p;
    k.flags = wire::flag::Key;
    auto pl = std::make_shared<const Bytes>(100, 1);
    c.on_video(p, pl);  // delta before any IDR: ignored
    CHECK(c.entries().empty());
    c.on_video(k, pl);
    c.on_video(p, pl);
    c.on_video(p, pl);
    CHECK_EQ(c.entries().size(), size_t(3));
    c.on_video(k, pl);  // new GOP replaces the old
    CHECK_EQ(c.entries().size(), size_t(1));
    wire::Header d;
    d.flags = wire::flag::Discont;
    c.on_video(d, pl);  // broken chain: drop until next IDR
    CHECK(c.entries().empty());
    auto big = std::make_shared<const Bytes>(20'000, 1);
    c.on_video(k, big);  // larger than the cap: not cached
    CHECK(c.entries().empty());
}
