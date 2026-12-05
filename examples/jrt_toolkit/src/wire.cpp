#include "jrt/wire.hpp"

#include <cstring>

#include "jrt/bytes.hpp"
#include "jrt/crc.hpp"

namespace jrt::wire {

const char* to_string(Status s) {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::NeedMore: return "need-more";
        case Status::BadMagic: return "bad-magic";
        case Status::BadVersion: return "bad-version";
        case Status::BadType: return "bad-type";
        case Status::TooLarge: return "too-large";
        case Status::BadCrc: return "bad-crc";
    }
    return "?";
}

void encode(const Header& h, uint8_t* o) {
    put_u32(o + 0, kMagic);
    o[4] = kVersion;
    o[5] = uint8_t(h.type);
    put_u16(o + 6, h.flags);
    put_u32(o + 8, h.seq);
    put_u32(o + 12, h.len);
    put_u64(o + 16, uint64_t(h.src_ns));
    put_u64(o + 24, uint64_t(h.relay_ns));
    put_u32(o + 32, uint32_t(h.uplink_us));
    put_u32(o + 36, h.crc);
}

Status decode(const uint8_t* p, size_t n, Header& h) {
    if (n < kHeaderSize) return Status::NeedMore;
    if (get_u32(p) != kMagic) return Status::BadMagic;
    if (p[4] != kVersion) return Status::BadVersion;
    const uint8_t t = p[5];
    if (t < uint8_t(Type::Video) || t > uint8_t(Type::Objects)) return Status::BadType;
    h.type = Type(t);
    h.flags = get_u16(p + 6);
    h.seq = get_u32(p + 8);
    h.len = get_u32(p + 12);
    h.src_ns = int64_t(get_u64(p + 16));
    h.relay_ns = int64_t(get_u64(p + 24));
    h.uplink_us = int32_t(get_u32(p + 32));
    h.crc = get_u32(p + 36);
    if (h.len > kMaxPayload) return Status::TooLarge;
    return Status::Ok;
}

std::vector<uint8_t> make_frame(Header h, const uint8_t* payload, size_t n) {
    h.len = uint32_t(n);
    h.crc = crc32(payload, n);
    std::vector<uint8_t> out(kHeaderSize + n);
    encode(h, out.data());
    if (n) std::memcpy(out.data() + kHeaderSize, payload, n);
    return out;
}

void Reader::feed(const uint8_t* p, size_t n) {
    if (off_ > 0 && off_ >= buf_.size() / 2) {  // compact before growing
        buf_.erase(buf_.begin(), buf_.begin() + long(off_));
        off_ = 0;
    }
    buf_.insert(buf_.end(), p, p + n);
}

Status Reader::next(Frame& out) {
    const size_t avail = buf_.size() - off_;
    Header h;
    const Status s = decode(buf_.data() + off_, avail, h);
    if (s != Status::Ok) return s;
    if (avail < kHeaderSize + h.len) return Status::NeedMore;
    const uint8_t* body = buf_.data() + off_ + kHeaderSize;
    if (verify_ && crc32(body, h.len) != h.crc) return Status::BadCrc;
    out.h = h;
    out.payload.assign(body, body + h.len);
    off_ += kHeaderSize + h.len;
    if (off_ == buf_.size()) {
        buf_.clear();
        off_ = 0;
    }
    return Status::Ok;
}

void encode_ping(const PingPayload& p, uint8_t* o) {
    put_u32(o, p.id);
    put_u64(o + 4, uint64_t(p.t1));
    put_u64(o + 12, uint64_t(p.t2));
    put_u64(o + 20, uint64_t(p.t3));
}

bool decode_ping(const uint8_t* p, size_t n, PingPayload& out) {
    if (n < kPingSize) return false;
    out.id = get_u32(p);
    out.t1 = int64_t(get_u64(p + 4));
    out.t2 = int64_t(get_u64(p + 12));
    out.t3 = int64_t(get_u64(p + 20));
    return true;
}

}  // namespace jrt::wire
