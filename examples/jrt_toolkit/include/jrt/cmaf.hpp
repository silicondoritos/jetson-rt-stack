// =============================================================================
// jrt/cmaf.hpp   live CMAF packager: one encode, LL-HLS and DASH from the same bytes
// =============================================================================
// Turns the relay's access units into CMAF chunks ("parts") and segments, and
// describes them two ways: an LL-HLS media playlist (RFC 8216bis: parts,
// preload hints, blocking reload) and a DASH MPD (SegmentTimeline, $Number$).
// Both point at the same objects, so HLS and DASH viewers share one cache:
//
//   init-<k>.mp4        ftyp + moov (k bumps when SPS/PPS change)
//   part-<msn>.<i>.m4s  one CMAF chunk: [prft] moof + mdat, ~part_target long
//   seg-<msn>.m4s       the concatenation of that segment's parts
//
// Segmentation rules:
//   * a segment always starts with an IDR, and closes at the first IDR after
//     segment_target, so every segment is independently decodable;
//   * a part never exceeds part_target (the LL-HLS PART-TARGET contract): it
//     is closed before a frame that would push it over;
//   * a frame's duration is only known when the next frame arrives (it is the
//     difference of their capture times), so a part closes one frame interval
//     after its last frame was captured. That is the packager's entire
//     latency cost; timestamps are real capture times, never invented.
//
// Timeline: decode time = capture time (sender's monotonic clock) rebased to
// the first frame, in 90 kHz ticks. A gap or step over max_gap (ingest restart,
// encoder stall) is cut: the media timeline continues without the hole and the
// next segment is flagged as a discontinuity (EXT-X-DISCONTINUITY, a new DASH
// Period anchored at its wall-clock start).
//
// Not thread-safe: owned by the relay's network loop. Complete segments are
// handed to the recorder thread as shared, immutable bytes.
// =============================================================================
#pragma once
#include <cstddef>
#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "jrt/fmp4.hpp"

namespace jrt::cmaf {

using SharedBytes = std::shared_ptr<const fmp4::Bytes>;

struct Options {
    double part_target_s = 0.2;     // LL-HLS PART-TARGET
    double segment_target_s = 1.0;  // close at the first IDR after this
    int window_segments = 6;        // complete segments kept and listed
    int part_window_segments = 2;   // complete segments that still list their parts
    double max_gap_s = 2.0;         // larger capture-time gaps start a discontinuity
};

struct Part {
    SharedBytes bytes;
    uint64_t dts = 0;
    uint32_t duration = 0;  // 90 kHz ticks
    bool independent = false;
};

struct Segment {
    uint64_t msn = 0;
    uint64_t dts = 0;
    uint64_t duration = 0;  // sum of part durations, 90 kHz
    int64_t wall_ms = 0;    // capture wall clock of the first frame (EXT-X-PROGRAM-DATE-TIME)
    uint32_t init_id = 0;
    uint32_t discontinuity_seq = 0;
    bool discontinuity = false;  // first segment after a gap / restart / new codec config
    bool complete = false;
    std::vector<Part> parts;
    size_t bytes() const;
};

struct PushResult {
    bool new_init = false;
    int parts_closed = 0;
    std::vector<uint64_t> segments_closed;  // msns that just became complete
};

class Packager {
   public:
    explicit Packager(Options o = {});

    // One access unit (Annex-B), its capture time on the sender's monotonic
    // clock, and its capture wall clock in ms (0 = unknown: falls back to the
    // previous frame's + duration).
    PushResult push(const uint8_t* au, size_t n, int64_t capture_ns, int64_t capture_wall_ms, bool key);
    // The ingest went away: close what is open; the next frame starts a discontinuity.
    PushResult end();

    // --- lookups (network loop) ---
    SharedBytes init(uint32_t id) const;
    uint32_t init_id() const { return init_id_; }
    const fmp4::VideoConfig* config() const { return cfg_ ? &*cfg_ : nullptr; }
    const Segment* segment(uint64_t msn) const;
    const Part* part(uint64_t msn, size_t index) const;  // completed parts only
    bool live() const { return !segs_.empty(); }
    // Position of the next part to be completed (the LL-HLS preload hint).
    uint64_t next_msn() const;
    size_t next_part() const;
    // True once the playlist contains `msn` (and part `part` of it, if given):
    // the answer to an LL-HLS blocking reload (_HLS_msn / _HLS_part).
    bool has(uint64_t msn, std::optional<size_t> part) const;
    double bitrate_bps() const;  // over the window, for DASH @bandwidth / HLS BANDWIDTH

    // --- manifests ---
    std::string hls_playlist() const;
    // `now_wall_ms` = publishTime; AST is fixed per stream (first frame's wall clock).
    std::string dash_mpd(int64_t now_wall_ms) const;
    // Master playlist: one variant (CODECS, RESOLUTION, BANDWIDTH) pointing at index.m3u8.
    std::string hls_master() const;

    const Options& options() const { return opt_; }
    uint64_t total_parts() const { return part_seq_; }

   private:
    struct Pending {
        SharedBytes sample;  // AVCC
        uint64_t dts = 0;
        int64_t wall_ms = 0;
        bool key = false;
    };
    void close_part(PushResult& r);
    void close_segment(PushResult& r);
    void open_segment(uint64_t dts, int64_t wall_ms);
    void trim();
    uint64_t part_ticks() const;

    Options opt_;
    std::optional<fmp4::VideoConfig> cfg_;
    uint32_t init_id_ = 0;
    std::deque<std::pair<uint32_t, SharedBytes>> inits_;  // every init a listed segment still needs

    std::deque<Segment> segs_;  // complete ones, then at most one open one at the back
    std::vector<fmp4::Sample> part_samples_;
    uint64_t part_dts_ = 0;
    int64_t part_wall_ms_ = 0;
    uint64_t part_dur_ = 0;
    std::optional<Pending> pending_;

    // Capture stamps carry network and encoder jitter; the media timeline is
    // locked to the frame period instead (see Packager::dejitter).
    uint64_t dejitter(uint64_t raw, uint64_t prev);
    uint64_t frame_period() const;
    int64_t prev_raw_ = -1;
    std::array<int32_t, 32> err_{};  // recent arrival minus slot, ticks (lower envelope = offset)
    size_t err_n_ = 0;
    int64_t off_ref_ = 0;  // offset at the end of warm-up; only drift from it is corrected
    double jit_ = 0;       // mean arrival delay above the envelope, ticks
    std::array<uint32_t, 15> iv_{};  // recent raw inter-frame intervals, for the median
    size_t iv_n_ = 0;

    bool have_base_ = false;
    int64_t base_ns_ = 0;     // capture time that maps to timeline_off_
    uint64_t timeline_off_ = 0;
    uint64_t last_dts_ = 0;
    uint32_t last_dur_ = 3000;
    bool next_discont_ = false;
    uint32_t disc_seq_ = 0;
    uint64_t next_msn_ = 0;
    uint32_t frag_seq_ = 0;
    uint64_t part_seq_ = 0;
    int target_duration_s_ = 1;
    int64_t ast_ms_ = 0;  // DASH availabilityStartTime: wall clock at media time 0 of the first period
    struct Period {
        uint32_t disc_seq;
        uint64_t dts;
        int64_t wall_ms;
    };
    std::deque<Period> periods_;
};

// ISO-8601 UTC with milliseconds ("2026-12-05T06:09:38.123Z").
std::string iso8601_ms(int64_t unix_ms);

}  // namespace jrt::cmaf
