// =============================================================================
// jrt/gop_cache.hpp   last GOP, so a new viewer gets a picture immediately
// =============================================================================
// A viewer that joins mid-GOP cannot decode anything until the next IDR, which
// with a 0.5 s IDR interval means up to half a second of black screen. The
// relay instead replays the current GOP (IDR + the P-frames since) to the new
// viewer, flagged Catchup: the viewer decodes them (decoders run far faster
// than real time) but only renders live frames. Startup is near-instant and
// the viewer is still exactly at the live edge once it catches up.
//
// Bounded by bytes: if a GOP outgrows the cap the cache empties and waits for
// the next IDR rather than replaying a partial (undecodable) GOP.
// =============================================================================
#pragma once
#include <cstddef>
#include <vector>

#include "jrt/send_queue.hpp"
#include "jrt/wire.hpp"

namespace jrt {

class GopCache {
   public:
    struct Entry {
        wire::Header h;
        SharedBytes payload;
    };
    explicit GopCache(size_t max_bytes = 8u << 20) : max_bytes_(max_bytes) {}

    void on_video(const wire::Header& h, SharedBytes payload);
    void clear();
    const std::vector<Entry>& entries() const { return gop_; }
    size_t bytes() const { return bytes_; }

   private:
    size_t max_bytes_;
    size_t bytes_ = 0;
    std::vector<Entry> gop_;
};

}  // namespace jrt
