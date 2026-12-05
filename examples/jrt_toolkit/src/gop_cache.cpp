#include "jrt/gop_cache.hpp"

namespace jrt {

void GopCache::clear() {
    gop_.clear();
    bytes_ = 0;
}

void GopCache::on_video(const wire::Header& h, SharedBytes payload) {
    const size_t sz = payload ? payload->size() : 0;
    if (h.flags & wire::flag::Key) {
        clear();
        if (sz > max_bytes_) return;
        gop_.push_back({h, std::move(payload)});
        bytes_ = sz;
        return;
    }
    if (gop_.empty()) return;  // no IDR yet: nothing decodable to replay
    if ((h.flags & wire::flag::Discont) || bytes_ + sz > max_bytes_) {
        clear();  // the chain is broken or too large: wait for the next IDR
        return;
    }
    gop_.push_back({h, std::move(payload)});
    bytes_ += sz;
}

}  // namespace jrt
