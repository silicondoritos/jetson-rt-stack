// CMAF packager: segmentation invariants, LL-HLS playlist and blocking-reload
// semantics, DASH timeline, discontinuities and codec changes, all without a
// network. Frames are real-SPS IDRs and fake P slices at 30 fps.
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "jrt/cmaf.hpp"
#include "jrt/fmp4.hpp"
#include "jrt_test.hpp"

using namespace jrt;

namespace {

std::vector<uint8_t> hexv(const char* s) {
    std::vector<uint8_t> v;
    for (size_t i = 0; s[i] && s[i + 1]; i += 2) v.push_back(uint8_t(std::stoi(std::string(s + i, 2), nullptr, 16)));
    return v;
}

const char* kSps360 = "6764001eacb201405ff2e022000003000200000300781e2c5c90";
const char* kSps1080 = "674d4028d900780227e5c044000003000400000300f03c60c920";
const char* kPps = "68ebc3cb22c0";

std::vector<uint8_t> au(bool idr, const char* sps = kSps360, size_t bytes = 2000) {
    std::vector<uint8_t> a;
    const uint8_t sc[4] = {0, 0, 0, 1};
    auto add = [&](const std::vector<uint8_t>& nal) {
        a.insert(a.end(), sc, sc + 4);
        a.insert(a.end(), nal.begin(), nal.end());
    };
    if (idr) {
        add(hexv(sps));
        add(hexv(kPps));
    }
    std::vector<uint8_t> slice(bytes, 0x5A);
    slice[0] = idr ? 0x65 : 0x41;
    slice[1] = 0x88;
    add(slice);
    return a;
}

constexpr int64_t kFrameNs = 33'333'333;
constexpr int64_t kWall0 = 1'765'000'000'000;

struct Feed {
    cmaf::Packager pk;
    int64_t t = 1'000'000'000;
    int frame = 0;
    int gop;
    explicit Feed(cmaf::Options o = {}, int g = 15) : pk(o), gop(g) {}
    cmaf::PushResult step(const char* sps = kSps360) {
        const bool idr = frame % gop == 0;
        const auto a = au(idr, sps);
        auto r = pk.push(a.data(), a.size(), t, kWall0 + (t - 1'000'000'000) / 1'000'000, idr);
        t += kFrameNs;
        ++frame;
        return r;
    }
    void run(int n) {
        for (int i = 0; i < n; ++i) step();
    }
};

size_t count(const std::string& s, const std::string& needle) {
    size_t n = 0;
    for (size_t p = s.find(needle); p != std::string::npos; p = s.find(needle, p + 1)) ++n;
    return n;
}

}  // namespace

JRT_TEST(cmaf_nothing_before_first_idr) {
    cmaf::Packager pk;
    const auto p = au(false);
    pk.push(p.data(), p.size(), 0, kWall0, false);
    CHECK(!pk.live());
    CHECK(pk.hls_playlist().empty());
}

JRT_TEST(cmaf_parts_never_exceed_target_and_segments_start_independent) {
    Feed f;  // IDR every 0.5 s, part target 0.2 s, segment target 1.0 s
    f.run(30 * 8);
    CHECK(f.pk.live());
    uint64_t msn = f.pk.next_msn();
    int complete = 0;
    for (uint64_t m = 0; m < msn; ++m) {
        const cmaf::Segment* s = f.pk.segment(m);
        if (!s || !s->complete) continue;
        ++complete;
        CHECK(!s->parts.empty() && s->parts.front().independent);  // starts on the IDR
        uint64_t sum = 0, dts = s->dts;
        for (const auto& p : s->parts) {
            CHECK(p.duration <= 18'000u);       // PART-TARGET honoured
            CHECK_EQ(p.dts, dts);               // parts tile the segment with no gap
            dts += p.duration;
            sum += p.duration;
        }
        CHECK_EQ(sum, s->duration);
        CHECK(s->duration >= 90'000u && s->duration <= 90'000u + 3'000u);  // closes at the first IDR >= 1 s
    }
    CHECK_EQ(complete, 6);  // window
}

JRT_TEST(cmaf_part_closes_as_soon_as_it_is_full) {
    Feed f;
    f.run(1);  // IDR pending
    int closed = 0;
    for (int i = 0; i < 6; ++i) closed += f.step().parts_closed;
    // 6 frames x 33.3 ms = 200 ms: the part is published when the 7th frame
    // arrives (the earliest moment frame 6's duration is known), not at the 8th.
    CHECK_EQ(closed, 1);
    const cmaf::Part* p = f.pk.part(0, 0);
    CHECK(p != nullptr);
    if (p) CHECK_EQ(p->duration, 18'000u);
}

JRT_TEST(cmaf_part_bytes_are_valid_fragments_with_capture_time) {
    Feed f;
    f.run(60);
    const cmaf::Part* p = f.pk.part(0, 0);
    CHECK(p && p->bytes);
    if (!p || !p->bytes) return;
    const auto bx = fmp4::boxes(p->bytes->data(), p->bytes->size());
    CHECK(bx.size() == 3 && bx[0].type == fmp4::fourcc("prft") && bx[1].type == fmp4::fourcc("moof") &&
          bx[2].type == fmp4::fourcc("mdat"));
    const auto init = f.pk.init(f.pk.init_id());
    CHECK(init && fmp4::boxes(init->data(), init->size()).size() == 2);
}

JRT_TEST(cmaf_hls_playlist_shape) {
    Feed f;
    f.run(30 * 3 + 10);
    const std::string pl = f.pk.hls_playlist();
    CHECK(pl.rfind("#EXTM3U\n", 0) == 0);
    CHECK(pl.find("#EXT-X-SERVER-CONTROL:CAN-BLOCK-RELOAD=YES,PART-HOLD-BACK=0.600") != std::string::npos);
    CHECK(pl.find("#EXT-X-PART-INF:PART-TARGET=0.200") != std::string::npos);
    CHECK(pl.find("#EXT-X-MAP:URI=\"init-1.mp4\"") != std::string::npos);
    CHECK(pl.find("#EXT-X-PROGRAM-DATE-TIME:2025-") != std::string::npos);
    CHECK_EQ(count(pl, "#EXTINF:"), size_t(3));  // 3.3 s: three complete 1 s segments, the 4th open
    CHECK(pl.find("seg-0.m4s") != std::string::npos);
    CHECK(pl.find("INDEPENDENT=YES") != std::string::npos);
    const std::string hint = "#EXT-X-PRELOAD-HINT:TYPE=PART,URI=\"part-" + std::to_string(f.pk.next_msn()) + "." +
                             std::to_string(f.pk.next_part()) + ".m4s\"";
    CHECK(pl.find(hint) != std::string::npos);
    CHECK(pl.back() == '\n');
    const std::string master = f.pk.hls_master();
    CHECK(master.find("CODECS=\"avc1.64001E\",RESOLUTION=640x360,FRAME-RATE=30.000") != std::string::npos);
}

JRT_TEST(cmaf_old_segments_stop_listing_parts) {
    cmaf::Options o;
    o.window_segments = 5;
    o.part_window_segments = 1;
    Feed f(o);
    f.run(30 * 7);
    const std::string pl = f.pk.hls_playlist();
    const uint64_t first = f.pk.next_msn() - 5;
    CHECK(pl.find("#EXT-X-MEDIA-SEQUENCE:" + std::to_string(first)) != std::string::npos);
    CHECK(pl.find("part-" + std::to_string(first) + ".") == std::string::npos);  // too old for parts
    CHECK(pl.find("seg-" + std::to_string(first) + ".m4s") != std::string::npos);
    CHECK(pl.find("part-" + std::to_string(f.pk.next_msn() - 1) + ".0.m4s") != std::string::npos);
    CHECK(f.pk.segment(first - 1) == nullptr);  // evicted
}

JRT_TEST(cmaf_blocking_reload_readiness) {
    Feed f;
    f.run(40);
    const uint64_t m = f.pk.next_msn();
    const size_t p = f.pk.next_part();
    CHECK(f.pk.has(m - 1, std::nullopt));  // complete
    CHECK(!f.pk.has(m, std::nullopt));     // still open
    if (p > 0) CHECK(f.pk.has(m, p - 1));
    CHECK(!f.pk.has(m, p));                // the preload-hinted part is not there yet
    while (f.pk.next_part() == p && f.pk.next_msn() == m) f.step();
    CHECK(f.pk.has(m, p));                 // and appears exactly when it is published
    CHECK(!f.pk.has(m + 5, std::nullopt));
}

JRT_TEST(cmaf_gap_starts_discontinuity_and_new_period) {
    Feed f;
    f.run(45);
    f.t += 5'000'000'000;  // encoder stalls for 5 s
    f.frame = 0;           // and restarts on an IDR
    f.run(60);
    const std::string pl = f.pk.hls_playlist();
    CHECK_EQ(count(pl, "#EXT-X-DISCONTINUITY\n"), size_t(1));
    const std::string mpd = f.pk.dash_mpd(kWall0 + 60'000);
    CHECK_EQ(count(mpd, "<Period "), size_t(2));
    // anchored at its wall clock: 45 frames + 5 s after the first frame (ms-truncated wall stamps)
    CHECK(mpd.find("<Period id=\"p1\" start=\"PT6.499S\">") != std::string::npos);
    // the media timeline has no hole: every listed segment starts where the previous ended
    uint64_t prev_end = 0;
    bool first = true, contiguous = true;
    for (uint64_t m = 0; m < f.pk.next_msn(); ++m) {
        const auto* s = f.pk.segment(m);
        if (!s || !s->complete) continue;
        if (!first && s->dts != prev_end) contiguous = false;
        prev_end = s->dts + s->duration;
        first = false;
    }
    CHECK(contiguous);
}

JRT_TEST(cmaf_codec_change_emits_new_init_and_map) {
    Feed f;
    f.run(40);
    const uint32_t before = f.pk.init_id();
    f.frame = 0;
    for (int i = 0; i < 40; ++i) f.step(kSps1080);
    CHECK_EQ(f.pk.init_id(), before + 1);
    const std::string pl = f.pk.hls_playlist();
    CHECK(pl.find("#EXT-X-MAP:URI=\"init-1.mp4\"") != std::string::npos);
    CHECK(pl.find("#EXT-X-MAP:URI=\"init-2.mp4\"") != std::string::npos);
    CHECK(pl.find("#EXT-X-DISCONTINUITY\n") != std::string::npos);
    CHECK(f.pk.config() && f.pk.config()->width == 1920);
    CHECK(f.pk.init(1) != nullptr);  // still referenced by listed segments
}

JRT_TEST(cmaf_dash_timeline_matches_segments) {
    Feed f;
    f.run(30 * 4);
    const std::string mpd = f.pk.dash_mpd(kWall0 + 4000);
    CHECK(mpd.find("type=\"dynamic\"") != std::string::npos);
    CHECK(mpd.find("availabilityStartTime=\"2025-") != std::string::npos);
    CHECK(mpd.find("codecs=\"avc1.64001E\" width=\"640\" height=\"360\"") != std::string::npos);
    CHECK(mpd.find("media=\"seg-$Number$.m4s\" startNumber=\"0\"") != std::string::npos);
    size_t listed = count(mpd, "<S t=");
    size_t complete = 0;
    for (uint64_t m = 0; m < f.pk.next_msn(); ++m)
        if (const auto* s = f.pk.segment(m); s && s->complete) {
            ++complete;
            const std::string want = "<S t=\"" + std::to_string(s->dts) + "\" d=\"" + std::to_string(s->duration) + "\"/>";
            CHECK(mpd.find(want) != std::string::npos);
        }
    CHECK_EQ(listed, complete);
    CHECK(mpd.find("<UTCTiming") != std::string::npos);
}

JRT_TEST(cmaf_end_flushes_and_resumes_as_discontinuity) {
    Feed f;
    f.run(20);
    const auto r = f.pk.end();
    CHECK(!r.segments_closed.empty());
    CHECK(!f.pk.has(f.pk.next_msn(), std::nullopt));
    f.frame = 0;
    f.run(40);
    CHECK_EQ(count(f.pk.hls_playlist(), "#EXT-X-DISCONTINUITY\n"), size_t(1));
}

namespace {
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
// Sample durations of one part, read back from its moof/traf/trun.
std::vector<uint32_t> trun_durations(const fmp4::Bytes& b) {
    std::vector<uint32_t> out;
    auto child = [](const uint8_t* p, const fmp4::BoxRef& parent, uint32_t type) -> const fmp4::BoxRef* {
        static thread_local std::vector<fmp4::BoxRef> kids;
        kids = fmp4::boxes(p + parent.off + parent.header, parent.size - parent.header);
        for (auto& k : kids)
            if (k.type == type) {
                static thread_local fmp4::BoxRef r;
                r = k;
                r.off += parent.off + parent.header;
                return &r;
            }
        return nullptr;
    };
    for (const auto& top : fmp4::boxes(b.data(), b.size())) {
        if (top.type != fmp4::fourcc("moof")) continue;
        const fmp4::BoxRef* traf = child(b.data(), top, fmp4::fourcc("traf"));
        if (!traf) return out;
        const fmp4::BoxRef t = *traf;
        const fmp4::BoxRef* trun = child(b.data(), t, fmp4::fourcc("trun"));
        if (!trun) return out;
        const uint8_t* p = b.data() + trun->off + trun->header;
        const uint32_t flags = be32(p) & 0xFFFFFF, n = be32(p + 4);
        p += 8 + (flags & 0x1 ? 4 : 0) + (flags & 0x4 ? 4 : 0);
        for (uint32_t i = 0; i < n; ++i) {
            if (flags & 0x100) out.push_back(be32(p)), p += 4;
            p += (flags & 0x200 ? 4 : 0) + (flags & 0x400 ? 4 : 0) + (flags & 0x800 ? 4 : 0);
        }
    }
    return out;
}
}  // namespace

// Arrival-stamped capture times jitter (alternating +/-16 ms, plus 0..5 ms);
// the media timeline must still advance by exactly one period per frame
// almost always (a 1/fps output timebase, like ffmpeg's, then never sees two
// frames on one tick), track the capture clock, survive a dropped frame, and
// follow a source whose real rate differs from the declared one.
JRT_TEST(cmaf_dejitters_bursty_capture_times) {
    struct Case {
        const char* sps;
        int64_t frame_ns;
    };
    const char* kNoVui = "6742c00dd90141fb0110000003001000000303c0f142a480";
    // VUI rate, estimated rate, a 29.97 source declaring 30, a source 0.5 % faster than it declares
    for (const Case cs : {Case{kSps360, kFrameNs}, Case{kNoVui, kFrameNs}, Case{kSps360, 33'366'700}, Case{kSps360, 33'166'667}}) {
        cmaf::Options o;
        o.window_segments = 100;  // keep every segment for inspection
        cmaf::Packager pk(o);
        uint32_t lcg = 7;
        const int64_t t = 1'000'000'000;
        const int n = 300, drop = 200;
        for (int i = 0; i < n; ++i) {
            if (i == drop) continue;
            lcg = lcg * 1664525u + 1013904223u;
            const int64_t jit = (i % 2 ? -16'000'000 : 16'000'000) + int64_t(lcg >> 24) * 20'000;
            const bool idr = i % 15 == 0;
            const auto a = au(idr, cs.sps);
            pk.push(a.data(), a.size(), t + int64_t(i) * cs.frame_ns + jit, kWall0 + int64_t(i) * 33, idr);
        }
        std::vector<uint32_t> d;
        for (uint64_t m = 0; m < pk.next_msn(); ++m)
            if (const cmaf::Segment* s = pk.segment(m))
                for (const auto& p : s->parts)
                    for (uint32_t x : trun_durations(*p.bytes)) d.push_back(x);
        CHECK(d.size() > 250);
        size_t exact = 0, short_ = 0;
        for (size_t i = 20; i < d.size(); ++i) {  // after the period estimate settles
            CHECK(d[i] >= 2250 && d[i] <= 6750);
            exact += d[i] == 3000;
            short_ += d[i] < 3000;
        }
        const size_t steady = d.size() - 20;
        if (cs.frame_ns == kFrameNs) {  // at its declared rate: exactly one period, never shorter
            CHECK(exact * 10 >= steady * 9);
            CHECK_EQ(short_, size_t(0));
        }
        uint64_t total = 0;
        for (uint32_t x : d) total += x;
        // locked to capture time: the span covers the source's span (one frame dropped inside) within two periods
        const int64_t want = (int64_t(d.size()) + 1) * cs.frame_ns * 9 / 100'000;
        CHECK(std::abs(int64_t(total) - want) < 6000);
    }
}

// A stall long enough to reset the dejitter (over 15 periods, under max_gap),
// then the frames that queued behind it arriving 1 ms apart. Each one used to
// count as a fresh wild error after the fourth and got a 1-tick duration, which
// players read as two frames at the same time (ffmpeg: "non monotonically
// increasing dts").
JRT_TEST(cmaf_burst_after_stall_keeps_frame_spacing) {
    cmaf::Options o;
    o.window_segments = 100;
    cmaf::Packager pk(o);
    int64_t t = 1'000'000'000;
    for (int i = 0; i < 120; ++i) {
        const bool idr = i % 15 == 0;
        const auto a = au(idr);
        pk.push(a.data(), a.size(), t, kWall0 + (t - 1'000'000'000) / 1'000'000, idr);
        if (i == 59) {
            t += 600'000'000;  // the stall: 18 periods
        } else if (i >= 60 && i < 78) {
            t += 1'000'000;  // the queued frames come out together
        } else {
            t += kFrameNs;
        }
    }
    pk.end();
    std::vector<uint32_t> d;
    for (uint64_t m = 0; m < pk.next_msn(); ++m)
        if (const cmaf::Segment* s = pk.segment(m))
            for (const auto& p : s->parts)
                for (uint32_t x : trun_durations(*p.bytes)) d.push_back(x);
    CHECK(d.size() >= 115);
    uint32_t lo = UINT32_MAX;
    for (uint32_t x : d) lo = std::min(lo, x);
    CHECK(lo >= 1500);  // never less than half a period
}

// An "AU" of only SPS and PPS (an encoder that ends one after the PPS) has no
// picture: it must not become a sample. Written as one, it was a 0-byte sample
// and ffmpeg refused the whole segment ("error reading header").
JRT_TEST(cmaf_parameter_sets_alone_are_not_a_sample) {
    cmaf::Options o;
    o.window_segments = 100;
    cmaf::Packager pk(o);
    int64_t t = 1'000'000'000;
    std::vector<uint8_t> ps;
    for (const char* h : {kSps360, kPps}) {
        const auto v = hexv(h);
        ps.insert(ps.end(), {0, 0, 0, 1});
        ps.insert(ps.end(), v.begin(), v.end());
    }
    for (int i = 0; i < 60; ++i) {
        if (i % 15 == 0 && i > 0) pk.push(ps.data(), ps.size(), t, kWall0 + (t - 1'000'000'000) / 1'000'000, false);
        const bool idr = i % 15 == 0;
        const auto a = au(idr);
        pk.push(a.data(), a.size(), t, kWall0 + (t - 1'000'000'000) / 1'000'000, idr);
        t += kFrameNs;
    }
    pk.end();
    size_t n = 0;
    for (uint64_t m = 0; m < pk.next_msn(); ++m)
        if (const cmaf::Segment* s = pk.segment(m))
            for (const auto& p : s->parts)
                for (uint32_t x : trun_durations(*p.bytes)) {
                    CHECK(x >= 3000);
                    ++n;
                }
    CHECK_EQ(n, size_t(60));
}
