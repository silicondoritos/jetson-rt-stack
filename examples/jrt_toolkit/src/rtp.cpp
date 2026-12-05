#include "jrt/rtp.hpp"

#include "jrt/bytes.hpp"

namespace jrt::rtp {
namespace {
constexpr uint8_t kStart4[4] = {0, 0, 0, 1};
constexpr int kStapA = 24, kFuA = 28;
}  // namespace

bool parse(const uint8_t* p, size_t n, Packet& out) {
    if (n < 12 || (p[0] >> 6) != 2) return false;
    const bool padding = (p[0] >> 5) & 1;
    const bool ext = (p[0] >> 4) & 1;
    const size_t cc = p[0] & 0x0F;
    out.marker = (p[1] >> 7) != 0;
    out.pt = p[1] & 0x7F;
    out.seq = get_u16(p + 2);
    out.ts = get_u32(p + 4);
    out.ssrc = get_u32(p + 8);
    size_t off = 12 + 4 * cc;
    size_t end = n;
    if (off > end) return false;
    if (ext) {
        if (off + 4 > end) return false;
        off += 4 + 4 * size_t(get_u16(p + off + 2));
        if (off > end) return false;
    }
    if (padding) {
        const size_t pad = p[n - 1];
        if (pad == 0 || pad > end - off) return false;
        end -= pad;
    }
    out.payload = p + off;
    out.len = end - off;
    return true;
}

void H264Depacketizer::append_nal(const uint8_t* p, size_t n) {
    if (n == 0) return;
    au_.insert(au_.end(), kStart4, kStart4 + 4);
    au_.insert(au_.end(), p, p + n);
    h264::note_nal(info_, p[0]);
}

void H264Depacketizer::emit(bool corrupt_extra) {
    const bool corrupt = corrupt_ || corrupt_extra || in_fu_;
    if (au_.empty() && !corrupt) return;
    ++st_.aus;
    if (corrupt) ++st_.corrupt_aus;
    std::vector<uint8_t> au;
    au.swap(au_);
    const h264::AuInfo info = info_;
    info_ = h264::AuInfo{};
    corrupt_ = false;
    in_fu_ = false;
    sink_(std::move(au), info, ts_, corrupt);
}

void H264Depacketizer::restart() {
    if (!au_.empty() || in_fu_) emit(/*corrupt_extra=*/true);  // whatever was open can never be completed
    last_seq_ = bad_seq_ = -1;
    have_ts_ = corrupt_ = in_fu_ = false;
    first_ = true;
    ++st_.restarts;
}

void H264Depacketizer::push(const Packet& pkt) {
    ++st_.packets;
    bool gap = false;
    if (last_seq_ >= 0 && pkt.ssrc != ssrc_) restart();  // a different source: nothing carries over
    ssrc_ = pkt.ssrc;
    if (last_seq_ >= 0) {
        const uint16_t expected = uint16_t(last_seq_ + 1);
        const uint16_t diff = uint16_t(pkt.seq - expected);
        if (diff >= 0x8000) {
            // Older than what we have: reordered or duplicate, unless the source restarted and its
            // numbering began again. Two "old" packets in sequence are a restart (RFC 3550 A.1),
            // not reordering; without this a restarted encoder is dropped for up to 32768 packets.
            if (bad_seq_ >= 0 && pkt.seq == uint16_t(bad_seq_)) {
                restart();
                corrupt_ = true;  // the packet before this one was discarded as late: this AU is incomplete
            } else {
                bad_seq_ = uint16_t(pkt.seq + 1);
                ++st_.late;
                return;
            }
        }
    }
    bad_seq_ = -1;
    if (last_seq_ >= 0) {
        const uint16_t diff = uint16_t(pkt.seq - uint16_t(last_seq_ + 1));
        if (diff != 0) {
            st_.lost += diff;
            gap = true;
        }
    }
    last_seq_ = pkt.seq;

    // A new timestamp before the marker closed the previous AU: its marker
    // packet was lost, so it is incomplete by definition.
    if (have_ts_ && pkt.ts != ts_ && (!au_.empty() || corrupt_ || in_fu_)) emit(/*corrupt_extra=*/true);
    if (gap) corrupt_ = true;  // lost packets may belong to this AU: be conservative
    if (first_ && au_.empty() && !in_fu_) {
        // The first AU after (re)start: if packets before this one were lost there is no gap to see.
        // Trust it only if it begins with an access unit delimiter or an SPS, which only ever open an
        // AU; anything else may be the middle of one (a lost STAP-A of SPS/PPS before an IDR's first
        // fragment looks exactly like a complete IDR). Costs at most one GOP at startup.
        int t = pkt.len ? (pkt.payload[0] & 0x1F) : 0;
        if (t == kStapA) t = pkt.len >= 4 ? (pkt.payload[3] & 0x1F) : 0;
        if (t != 9 && t != 7) corrupt_ = true;
        first_ = false;
    }
    ts_ = pkt.ts;
    have_ts_ = true;

    const uint8_t* pl = pkt.payload;
    const size_t n = pkt.len;
    if (n < 1 || (pl[0] & 0x80)) {  // empty payload or forbidden_zero_bit set
        corrupt_ = true;
    } else {
        const int t = pl[0] & 0x1F;
        if (t >= 1 && t <= 23) {
            if (in_fu_) {
                corrupt_ = true;
                in_fu_ = false;
            }
            append_nal(pl, n);
        } else if (t == kStapA) {
            size_t off = 1;
            while (off + 2 <= n) {
                const size_t sz = get_u16(pl + off);
                off += 2;
                if (sz == 0 || off + sz > n) {
                    corrupt_ = true;
                    break;
                }
                append_nal(pl + off, sz);
                off += sz;
            }
        } else if (t == kFuA) {
            if (n < 2) {
                corrupt_ = true;
            } else {
                const uint8_t fu = pl[1];
                const bool s = fu & 0x80, e = fu & 0x40;
                if (s) {
                    if (in_fu_) corrupt_ = true;  // previous fragment never ended
                    const uint8_t hdr = uint8_t((pl[0] & 0xE0) | (fu & 0x1F));
                    au_.insert(au_.end(), kStart4, kStart4 + 4);
                    au_.push_back(hdr);
                    au_.insert(au_.end(), pl + 2, pl + n);
                    h264::note_nal(info_, hdr);
                    in_fu_ = !e;
                } else if (!in_fu_) {
                    corrupt_ = true;  // middle/end fragment without its start
                } else {
                    au_.insert(au_.end(), pl + 2, pl + n);
                    if (e) in_fu_ = false;
                }
            }
        } else {
            ++st_.unsupported;
            corrupt_ = true;
        }
    }

    if (pkt.marker) emit(false);
}

}  // namespace jrt::rtp
