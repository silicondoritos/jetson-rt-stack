#include "jrt/h264.hpp"

#include <algorithm>
#include <cstdio>

namespace jrt::h264 {
namespace {

// Index of the next 00 00 01 at or after `from`, or npos.
size_t find_start(const uint8_t* p, size_t n, size_t from) {
    for (size_t i = from; i + 2 < n; ++i) {
        if (p[i + 2] > 1) {  // fast skip: a start code cannot end here
            i += 2;
            continue;
        }
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) return i;
    }
    return size_t(-1);
}

size_t strip_trailing_zeros(const uint8_t* p, size_t begin, size_t end) {
    while (end > begin && p[end - 1] == 0) --end;
    return end;
}

constexpr uint8_t kStart4[4] = {0, 0, 0, 1};

}  // namespace

std::vector<Nal> split(const uint8_t* p, size_t n) {
    std::vector<Nal> out;
    size_t sc = find_start(p, n, 0);
    while (sc != size_t(-1)) {
        const size_t begin = sc + 3;
        const size_t next = find_start(p, n, begin);
        const size_t end = strip_trailing_zeros(p, begin, next == size_t(-1) ? n : next);
        if (end > begin) out.push_back({begin, end - begin, nal_type(p[begin])});
        sc = next;
    }
    return out;
}

void note_nal(AuInfo& info, uint8_t header) {
    const int t = nal_type(header);
    ++info.nals;
    if (t == kIdr) info.idr = info.vcl = true;
    else if (t == kSlice) info.vcl = true;
    else if (t == kSps) info.sps = true;
    else if (t == kPps) info.pps = true;
}

AuInfo classify(const uint8_t* p, size_t n) {
    AuInfo info;
    for (const Nal& nal : split(p, n)) note_nal(info, p[nal.off]);
    return info;
}

bool starts_new_au(const uint8_t* nal, size_t n, bool au_has_vcl) {
    if (!au_has_vcl || n == 0) return false;
    const int t = nal_type(nal[0]);
    if (t == kAud || t == kSps || t == kPps || t == kSei || (t >= 14 && t <= 18)) return true;
    if (t == kSlice || t == kIdr) {
        // first_mb_in_slice is ue(v); the value 0 is the single bit '1'.
        return n >= 2 && (nal[1] & 0x80) != 0;
    }
    return false;
}

std::string codec_string(const uint8_t* sps, size_t n) {
    if (n < 4 || nal_type(sps[0]) != kSps) return {};
    char buf[16];
    std::snprintf(buf, sizeof buf, "avc1.%02X%02X%02X", sps[1], sps[2], sps[3]);
    return buf;
}

std::string codec_string_from_au(const uint8_t* p, size_t n) {
    for (const Nal& nal : split(p, n))
        if (nal.type == kSps) return codec_string(p + nal.off, nal.len);
    return {};
}

void AuAssembler::feed(const uint8_t* p, size_t n) {
    buf_.insert(buf_.end(), p, p + n);
    for (;;) {
        if (nal_begin_ < 0) {
            const size_t sc = find_start(buf_.data(), buf_.size(), 0);
            if (sc == size_t(-1)) {  // garbage before the first start code: keep 2 bytes
                if (buf_.size() > 2) buf_.erase(buf_.begin(), buf_.end() - 2);
                return;
            }
            buf_.erase(buf_.begin(), buf_.begin() + long(sc));
            nal_begin_ = 3;
            scan_ = 3;
        }
        const size_t next = find_start(buf_.data(), buf_.size(), scan_);
        if (next == size_t(-1)) {
            // A start code may straddle feeds: resume two bytes back next time.
            scan_ = buf_.size() >= 2 ? std::max<size_t>(size_t(nal_begin_), buf_.size() - 2)
                                     : size_t(nal_begin_);
            return;
        }
        const size_t end = strip_trailing_zeros(buf_.data(), size_t(nal_begin_), next);
        if (end > size_t(nal_begin_)) on_nal(buf_.data() + nal_begin_, end - size_t(nal_begin_));
        buf_.erase(buf_.begin(), buf_.begin() + long(next));
        nal_begin_ = 3;
        scan_ = 3;
    }
}

void AuAssembler::flush() {
    if (nal_begin_ >= 0 && buf_.size() > size_t(nal_begin_)) {
        const size_t end = strip_trailing_zeros(buf_.data(), size_t(nal_begin_), buf_.size());
        if (end > size_t(nal_begin_)) on_nal(buf_.data() + nal_begin_, end - size_t(nal_begin_));
    }
    buf_.clear();
    nal_begin_ = -1;
    scan_ = 0;
    emit();
}

void AuAssembler::on_nal(const uint8_t* p, size_t n) {
    if (starts_new_au(p, n, info_.vcl)) emit();
    au_.insert(au_.end(), kStart4, kStart4 + 4);
    au_.insert(au_.end(), p, p + n);
    note_nal(info_, p[0]);
}

void AuAssembler::emit() {
    if (au_.empty()) return;
    std::vector<uint8_t> au;
    au.swap(au_);
    const AuInfo info = info_;
    info_ = AuInfo{};
    sink_(std::move(au), info);
}

}  // namespace jrt::h264
