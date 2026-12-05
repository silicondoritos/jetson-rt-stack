#include "jrt/cmaf.hpp"
#include "jrt/h264.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace jrt::cmaf {
namespace {

constexpr uint64_t kTs = fmp4::kTimescale;

uint64_t ticks(double s) { return uint64_t(std::llround(s * double(kTs))); }
double secs(uint64_t t) { return double(t) / double(kTs); }

void append(std::string& s, const char* fmt, auto... args) {
    char buf[512];
    const int n = std::snprintf(buf, sizeof buf, fmt, args...);
    if (n > 0) s.append(buf, size_t(std::min(n, int(sizeof buf) - 1)));
}

}  // namespace

std::string iso8601_ms(int64_t unix_ms) {
    const time_t sec = time_t(unix_ms / 1000);
    tm t{};
    gmtime_r(&sec, &t);
    char buf[96];  // sized for any int fields, so the compiler can prove no truncation
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                  t.tm_hour, t.tm_min, t.tm_sec, int(unix_ms % 1000));
    return buf;
}

size_t Segment::bytes() const {
    size_t n = 0;
    for (const Part& p : parts) n += p.bytes ? p.bytes->size() : 0;
    return n;
}

Packager::Packager(Options o) : opt_(o) {
    opt_.window_segments = std::max(opt_.window_segments, 2);
    opt_.part_window_segments = std::clamp(opt_.part_window_segments, 0, opt_.window_segments);
    target_duration_s_ = std::max(1, int(std::ceil(opt_.segment_target_s)));
}

uint64_t Packager::part_ticks() const { return ticks(opt_.part_target_s); }

PushResult Packager::push(const uint8_t* au, size_t n, int64_t capture_ns, int64_t wall_ms, bool key) {
    PushResult r;
    if (key || !cfg_) {
        auto c = fmp4::config_from_annexb(au, n);
        if (c && (!cfg_ || !(*c == *cfg_))) {
            if (cfg_) {  // new SPS/PPS mid-stream (resolution, profile): close out, restart on this IDR
                const PushResult e = end();
                r.parts_closed += e.parts_closed;
                r.segments_closed.insert(r.segments_closed.end(), e.segments_closed.begin(), e.segments_closed.end());
            }
            cfg_ = std::move(c);
            ++init_id_;
            inits_.emplace_back(init_id_, std::make_shared<const fmp4::Bytes>(fmp4::init_segment(*cfg_)));
            r.new_init = true;
        }
    }
    if (!cfg_) return r;  // nothing is decodable before the first SPS + PPS
    if (!h264::classify(au, n).vcl) return r;  // parameter sets alone: no picture, no sample
    const bool open = !segs_.empty() && !segs_.back().complete;
    if (!open && !pending_ && !key) return r;  // a segment must start on an IDR

    // --- timeline ---
    uint64_t dts;
    if (!have_base_) {
        have_base_ = true;
        base_ns_ = capture_ns;
        timeline_off_ = 0;
        dts = 0;
        prev_raw_ = 0;
        err_n_ = 0;
        jit_ = 0;
    } else {
        const uint64_t prev = pending_ ? pending_->dts : last_dts_;
        const int64_t rel = capture_ns - base_ns_;
        const uint64_t gap = ticks(opt_.max_gap_s);
        // ns -> 90 kHz, rounded (not truncated) so 30 frames of 33,333,333 ns are exactly 1 s
        uint64_t t = rel >= 0 ? timeline_off_ + (uint64_t(rel) * 9 + 50'000) / 100'000 : 0;
        const bool backwards = rel < 0 || t + gap < prev;
        if (backwards || t > prev + gap) {
            // Cut the hole out of the media timeline; the next segment is a discontinuity.
            const PushResult e = end();
            r.parts_closed += e.parts_closed;
            r.segments_closed.insert(r.segments_closed.end(), e.segments_closed.begin(), e.segments_closed.end());
            base_ns_ = capture_ns;
            timeline_off_ = last_dts_ + last_dur_;
            t = timeline_off_;
            prev_raw_ = int64_t(t);
            err_n_ = 0;
            jit_ = 0;
            if (!key) return r;
        } else {
            t = dejitter(t, prev);
        }
        dts = t;
    }
    if (wall_ms <= 0) wall_ms = pending_ ? pending_->wall_ms + int64_t((dts - pending_->dts) / 90) : 0;

    // --- the previous frame's duration is now known: place it ---
    if (pending_) {
        const uint32_t d = uint32_t(std::max<uint64_t>(1, dts - pending_->dts));
        if (!part_samples_.empty() && part_dur_ + d > part_ticks()) close_part(r);
        if (part_samples_.empty()) {
            part_dts_ = pending_->dts;
            part_wall_ms_ = pending_->wall_ms;
        }
        part_samples_.push_back({pending_->sample, d, pending_->key});
        part_dur_ += d;
        last_dts_ = pending_->dts;
        last_dur_ = d;
        pending_.reset();
        // Close eagerly when one more frame of the same length would not fit:
        // the part is published now instead of one frame later.
        if (part_dur_ + d > part_ticks()) close_part(r);
    }

    // --- segment boundary: first IDR at or after the target ---
    // (half a frame of tolerance: capture jitter must not push a boundary a whole GOP later)
    if (key && !segs_.empty() && !segs_.back().complete &&
        segs_.back().duration + part_dur_ + last_dur_ / 2 >= ticks(opt_.segment_target_s)) {
        close_part(r);
        close_segment(r);
    }
    if (segs_.empty() || segs_.back().complete) open_segment(dts, wall_ms);

    pending_ = Pending{std::make_shared<const fmp4::Bytes>(fmp4::avcc_from_annexb(au, n)), dts, wall_ms, key};
    trim();
    return r;
}

// Nominal frame period in 90 kHz ticks: the SPS VUI rate when the encoder
// wrote one, else the median of recent arrival intervals snapped to a
// standard rate when within 1 % of one; 0 = not known yet.
uint64_t Packager::frame_period() const {
    if (cfg_) {
        const auto& v = cfg_->sps_info;
        if (v.num_units_in_tick && v.time_scale) {
            const double fps = double(v.time_scale) / (2.0 * double(v.num_units_in_tick));
            if (fps >= 5 && fps <= 240) return uint64_t(std::llround(double(kTs) / fps));
        }
    }
    if (iv_n_ < 3) return 0;
    std::array<uint32_t, 15> v{};
    const size_t n = std::min(iv_n_, iv_.size());
    std::copy_n(iv_.begin(), n, v.begin());
    std::nth_element(v.begin(), v.begin() + n / 2, v.begin() + n);
    const double med = v[n / 2];
    for (const double fps : {24000 / 1001.0, 24.0, 25.0, 30000 / 1001.0, 30.0, 50.0, 60000 / 1001.0, 60.0, 15.0, 10.0}) {
        const double p = double(kTs) / fps;
        if (std::abs(med - p) < 0.01 * p) return uint64_t(std::llround(p));
    }
    return uint64_t(med);
}

// Arrival-stamped frames come in bursts (packet pacing, encoder output, the
// scheduler), so stamping samples with arrival time gives durations of 1 ms
// next to 60 ms on a steady 30 fps source, which players and remuxers read as
// a broken rate. Each frame is instead placed one nominal period after the
// last, and the capture clock is only used to notice drift:
//   - Delay is one-sided (a frame can arrive late, never before it was
//     captured), so the timeline's offset from capture time is the lower
//     envelope of (arrival - slot) over the last 32 frames, as in NTP's
//     minimum-delay filter; the frames that queued least define it.
//   - The offset at the end of a 16-frame warm-up is the reference. It is
//     usually not zero (an encoder's first IDR comes out late, then the next
//     frames burst), and a constant offset is harmless, so only drift away
//     from it is corrected: an eighth at a time, at most a quarter period per
//     frame, beyond a dead band of an eighth of a period. A source at its
//     nominal rate therefore gets durations of exactly one period, however
//     its frames arrive; a dropped frame or a 29.97 camera declaring 30 is
//     followed with slightly longer or shorter samples.
//   - A frame more than 2.5 periods (and four times the jitter) above the
//     envelope follows a burst of drops and keeps their slots. A frame far
//     late (a stall, a clock step) resyncs to capture time; one far early
//     (frames released together after a stall) keeps the period and moves
//     the capture mapping instead.
uint64_t Packager::dejitter(uint64_t raw, uint64_t prev) {
    if (prev_raw_ >= 0 && int64_t(raw) > prev_raw_) {
        iv_[iv_n_ % iv_.size()] = uint32_t(std::min<uint64_t>(raw - uint64_t(prev_raw_), UINT32_MAX));
        ++iv_n_;
    }
    prev_raw_ = int64_t(raw);
    const uint64_t P = frame_period();
    if (P == 0) return std::max(raw, prev + 1);
    const int64_t p = int64_t(P);
    int64_t slot = int64_t(prev + P);
    int64_t err = int64_t(raw) - slot;
    if (err > 15 * p || err < -4 * p) {
        err_n_ = 0;
        jit_ = 0;
        if (err > 0) return std::max(raw, prev + 1);  // late: the stall stays in the timeline
        // Early: the frames that queued behind a stall coming out together.
        // Keep the period and move the capture mapping so this frame sits on
        // its slot; going by capture time would give them durations of 1 tick.
        timeline_off_ += uint64_t(-err);
        prev_raw_ = slot;
        return uint64_t(slot);
    }
    const size_t n = std::min(err_n_, err_.size());
    int64_t env = err;
    for (size_t i = 0; i < n; ++i) env = std::min<int64_t>(env, err_[i]);
    if (n >= 8 && double(err - env) >= std::max(2.5 * double(p), 4.0 * jit_)) {  // several frames dropped
        const int64_t k = (err - env + p / 2) / p;
        slot += k * p;
        err -= k * p;
    }
    err_[err_n_ % err_.size()] = int32_t(std::clamp<int64_t>(err, INT32_MIN, INT32_MAX));
    ++err_n_;
    env = std::min(env, err);
    jit_ += (double(err - env) - jit_) / 16;
    if (err_n_ < 16) return uint64_t(slot);  // warm-up: hold the period exactly
    if (err_n_ == 16) off_ref_ = env;
    const int64_t drift = env - off_ref_;
    if (std::abs(drift) <= p / 8) return uint64_t(slot);
    const int64_t c = std::clamp(drift / 8, -p / 4, p / 4);
    // Moving the timeline by c moves every recorded arrival error by -c: keep
    // the window consistent, or the envelope lags and the loop overshoots.
    for (size_t i = 0; i < std::min(err_n_, err_.size()); ++i) err_[i] = int32_t(err_[i] - c);
    return uint64_t(slot + c);
}

PushResult Packager::end() {
    PushResult r;
    if (pending_) {  // the last frame's duration can only be guessed: use the previous one
        if (!part_samples_.empty() && part_dur_ + last_dur_ > part_ticks()) close_part(r);
        if (part_samples_.empty()) {
            part_dts_ = pending_->dts;
            part_wall_ms_ = pending_->wall_ms;
        }
        part_samples_.push_back({pending_->sample, last_dur_, pending_->key});
        part_dur_ += last_dur_;
        last_dts_ = pending_->dts;
        pending_.reset();
    }
    close_part(r);
    close_segment(r);
    if (have_base_) next_discont_ = true;
    trim();
    return r;
}

void Packager::close_part(PushResult& r) {
    if (part_samples_.empty() || segs_.empty() || segs_.back().complete) return;
    fmp4::FragmentInfo fi;
    fi.sequence = ++frag_seq_;
    fi.base_dts = part_dts_;
    fi.capture_wall_ms = part_wall_ms_;
    Part p;
    p.bytes = std::make_shared<const fmp4::Bytes>(fmp4::fragment(fi, part_samples_));
    p.dts = part_dts_;
    p.duration = uint32_t(part_dur_);
    p.independent = part_samples_.front().key;
    Segment& s = segs_.back();
    s.parts.push_back(std::move(p));
    s.duration += part_dur_;
    part_samples_.clear();
    part_dur_ = 0;
    ++part_seq_;
    ++r.parts_closed;
}

void Packager::close_segment(PushResult& r) {
    if (segs_.empty() || segs_.back().complete) return;
    Segment& s = segs_.back();
    if (s.parts.empty()) {  // opened but nothing landed in it: forget it, reuse its number
        segs_.pop_back();
        --next_msn_;
        return;
    }
    s.complete = true;
    target_duration_s_ = std::max(target_duration_s_, int(std::lround(secs(s.duration))));
    r.segments_closed.push_back(s.msn);
}

void Packager::open_segment(uint64_t dts, int64_t wall_ms) {
    Segment s;
    s.msn = next_msn_++;
    s.dts = dts;
    s.wall_ms = wall_ms;
    s.init_id = init_id_;
    if (periods_.empty()) {
        ast_ms_ = wall_ms;
        periods_.push_back({disc_seq_, dts, wall_ms});
    } else if (next_discont_ || (!segs_.empty() && segs_.back().init_id != init_id_)) {
        s.discontinuity = true;
        ++disc_seq_;
        periods_.push_back({disc_seq_, dts, wall_ms});
    }
    next_discont_ = false;
    s.discontinuity_seq = disc_seq_;
    segs_.push_back(std::move(s));
}

void Packager::trim() {
    auto complete = [&] {
        return size_t(std::count_if(segs_.begin(), segs_.end(), [](const Segment& s) { return s.complete; }));
    };
    while (complete() > size_t(opt_.window_segments)) segs_.pop_front();
    if (segs_.empty()) return;
    const uint32_t oldest_init = segs_.front().init_id;
    while (inits_.size() > 1 && inits_.front().first < oldest_init) inits_.pop_front();
    while (periods_.size() > 1 && periods_[1].disc_seq <= segs_.front().discontinuity_seq) periods_.pop_front();
}

SharedBytes Packager::init(uint32_t id) const {
    for (const auto& [k, b] : inits_)
        if (k == id) return b;
    return nullptr;
}

const Segment* Packager::segment(uint64_t msn) const {
    if (segs_.empty() || msn < segs_.front().msn) return nullptr;
    const uint64_t i = msn - segs_.front().msn;
    return i < segs_.size() ? &segs_[size_t(i)] : nullptr;
}

const Part* Packager::part(uint64_t msn, size_t index) const {
    const Segment* s = segment(msn);
    return s && index < s->parts.size() ? &s->parts[index] : nullptr;
}

uint64_t Packager::next_msn() const {
    if (!segs_.empty() && !segs_.back().complete) return segs_.back().msn;
    return next_msn_;
}

size_t Packager::next_part() const {
    if (!segs_.empty() && !segs_.back().complete) return segs_.back().parts.size();
    return 0;
}

bool Packager::has(uint64_t msn, std::optional<size_t> part) const {
    if (segs_.empty()) return false;
    if (msn < segs_.front().msn) return true;  // already slid out of the window
    const Segment* s = segment(msn);
    if (!s) return false;
    if (s->complete) return true;
    return part && *part < s->parts.size();
}

double Packager::bitrate_bps() const {
    uint64_t bytes = 0, dur = 0;
    for (const Segment& s : segs_)
        if (s.complete) {
            bytes += s.bytes();
            dur += s.duration;
        }
    return dur ? double(bytes) * 8.0 / secs(dur) : 0.0;
}

std::string Packager::hls_playlist() const {
    std::string p;
    if (segs_.empty()) return p;
    p.reserve(2048);
    const double pt = opt_.part_target_s;
    p += "#EXTM3U\n#EXT-X-VERSION:9\n";
    append(p, "#EXT-X-TARGETDURATION:%d\n", target_duration_s_);
    append(p, "#EXT-X-SERVER-CONTROL:CAN-BLOCK-RELOAD=YES,PART-HOLD-BACK=%.3f\n", 3.0 * pt);
    append(p, "#EXT-X-PART-INF:PART-TARGET=%.3f\n", pt);
    append(p, "#EXT-X-MEDIA-SEQUENCE:%llu\n", (unsigned long long)segs_.front().msn);
    append(p, "#EXT-X-DISCONTINUITY-SEQUENCE:%u\n", segs_.front().discontinuity_seq);
    p += "#EXT-X-INDEPENDENT-SEGMENTS\n";
    // Parts are listed for the open segment and the last part_window complete ones.
    size_t complete_total = 0;
    for (const Segment& s : segs_) complete_total += s.complete;
    size_t complete_seen = 0;
    uint32_t map = 0;
    for (size_t i = 0; i < segs_.size(); ++i) {
        const Segment& s = segs_[i];
        if (s.discontinuity && i > 0) p += "#EXT-X-DISCONTINUITY\n";
        if (s.init_id != map) {
            map = s.init_id;
            append(p, "#EXT-X-MAP:URI=\"init-%u.mp4\"\n", map);
        }
        if (s.wall_ms > 0) p += "#EXT-X-PROGRAM-DATE-TIME:" + iso8601_ms(s.wall_ms) + "\n";
        const bool list_parts =
            !s.complete || complete_total - complete_seen <= size_t(opt_.part_window_segments);
        if (s.complete) ++complete_seen;
        if (list_parts)
            for (size_t k = 0; k < s.parts.size(); ++k)
                append(p, "#EXT-X-PART:DURATION=%.5f,URI=\"part-%llu.%zu.m4s\"%s\n", secs(s.parts[k].duration),
                       (unsigned long long)s.msn, k, s.parts[k].independent ? ",INDEPENDENT=YES" : "");
        if (s.complete) append(p, "#EXTINF:%.5f,\nseg-%llu.m4s\n", secs(s.duration), (unsigned long long)s.msn);
    }
    append(p, "#EXT-X-PRELOAD-HINT:TYPE=PART,URI=\"part-%llu.%zu.m4s\"\n", (unsigned long long)next_msn(),
           next_part());
    return p;
}

std::string Packager::hls_master() const {
    std::string p;
    if (!cfg_) return p;
    p += "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-INDEPENDENT-SEGMENTS\n";
    const double bw = std::max(bitrate_bps(), 100'000.0);
    append(p, "#EXT-X-STREAM-INF:BANDWIDTH=%.0f,CODECS=\"%s\",RESOLUTION=%dx%d", bw * 1.2, cfg_->codec.c_str(),
           cfg_->width, cfg_->height);
    const auto& si = cfg_->sps_info;
    if (si.num_units_in_tick > 0 && si.time_scale > 0)
        append(p, ",FRAME-RATE=%.3f", double(si.time_scale) / (2.0 * si.num_units_in_tick));
    p += "\nindex.m3u8\n";
    return p;
}

std::string Packager::dash_mpd(int64_t now_wall_ms) const {
    std::string m;
    if (!cfg_ || periods_.empty()) return m;
    uint64_t window = 0;
    for (const Segment& s : segs_)
        if (s.complete) window += s.duration;
    m.reserve(4096);
    m += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    m += "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"dynamic\" "
         "profiles=\"urn:mpeg:dash:profile:isoff-live:2011,urn:mpeg:dash:profile:cmaf:2019\"\n";
    m += "     availabilityStartTime=\"" + iso8601_ms(ast_ms_) + "\" publishTime=\"" + iso8601_ms(now_wall_ms) +
         "\"\n";
    append(m,
           "     minimumUpdatePeriod=\"PT%.3fS\" minBufferTime=\"PT%.3fS\" timeShiftBufferDepth=\"PT%.3fS\"\n"
           "     maxSegmentDuration=\"PT%dS\" suggestedPresentationDelay=\"PT%.3fS\">\n",
           opt_.segment_target_s, opt_.segment_target_s, secs(window), target_duration_s_,
           2.0 * opt_.segment_target_s);
    const double bw = std::max(bitrate_bps(), 100'000.0);
    for (size_t pi = 0; pi < periods_.size(); ++pi) {
        const Period& per = periods_[pi];
        std::string tl;
        uint64_t first = 0;
        uint32_t init = 0;
        for (const Segment& s : segs_) {
            if (!s.complete || s.discontinuity_seq != per.disc_seq) continue;
            if (tl.empty()) {
                first = s.msn;
                init = s.init_id;
            }
            append(tl, "          <S t=\"%llu\" d=\"%llu\"/>\n", (unsigned long long)s.dts,
                   (unsigned long long)s.duration);
        }
        if (tl.empty()) continue;
        append(m, "  <Period id=\"p%u\" start=\"PT%.3fS\">\n", per.disc_seq,
               double(per.wall_ms - ast_ms_) / 1000.0);
        m += "    <AdaptationSet id=\"0\" contentType=\"video\" mimeType=\"video/mp4\" segmentAlignment=\"true\" "
             "startWithSAP=\"1\">\n";
        append(m, "      <Representation id=\"v%u\" codecs=\"%s\" width=\"%d\" height=\"%d\" bandwidth=\"%.0f\">\n",
               init, cfg_->codec.c_str(), cfg_->width, cfg_->height, bw * 1.2);
        append(m,
               "        <SegmentTemplate timescale=\"%llu\" presentationTimeOffset=\"%llu\" "
               "initialization=\"init-%u.mp4\" media=\"seg-$Number$.m4s\" startNumber=\"%llu\">\n",
               (unsigned long long)kTs, (unsigned long long)per.dts, init, (unsigned long long)first);
        m += "          <SegmentTimeline>\n" + tl + "          </SegmentTimeline>\n";
        m += "        </SegmentTemplate>\n      </Representation>\n    </AdaptationSet>\n  </Period>\n";
    }
    m += "  <UTCTiming schemeIdUri=\"urn:mpeg:dash:utc:http-iso:2014\" value=\"/time\"/>\n</MPD>\n";
    return m;
}

}  // namespace jrt::cmaf
