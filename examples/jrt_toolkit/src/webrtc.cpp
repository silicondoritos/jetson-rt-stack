#include "jrt/webrtc.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>

#include "jrt/bytes.hpp"
#include "jrt/crc.hpp"
#include "jrt/h264.hpp"
#include "jrt/ws.hpp"

namespace jrt::rtc {

std::array<uint8_t, 20> hmac_sha1(std::span<const uint8_t> key, std::span<const uint8_t> msg) {
    uint8_t k[64] = {0};
    if (key.size() > 64) {
        const auto d = ws::sha1(key.data(), key.size());
        std::memcpy(k, d.data(), d.size());
    } else if (!key.empty()) {
        std::memcpy(k, key.data(), key.size());
    }
    Bytes inner(64 + msg.size());
    for (int i = 0; i < 64; ++i) inner[size_t(i)] = uint8_t(k[i] ^ 0x36);
    if (!msg.empty()) std::memcpy(inner.data() + 64, msg.data(), msg.size());
    const auto ih = ws::sha1(inner.data(), inner.size());
    uint8_t outer[64 + 20];
    for (int i = 0; i < 64; ++i) outer[i] = uint8_t(k[i] ^ 0x5c);
    std::memcpy(outer + 64, ih.data(), 20);
    return ws::sha1(outer, sizeof outer);
}

std::string random_token(size_t n) {
    static constexpr char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device rd;
    std::string s(n, 'A');
    for (char& c : s) c = tbl[rd() % 62];
    return s;
}

Demux classify(const uint8_t* p, size_t n) {
    if (n == 0) return Demux::Unknown;
    if (p[0] <= 3) return Demux::Stun;
    if (p[0] >= 20 && p[0] <= 63) return Demux::Dtls;
    if (p[0] >= 128 && p[0] <= 191) return Demux::Rtp;
    return Demux::Unknown;
}

// --- STUN (RFC 5389) --------------------------------------------------------------

namespace stun {
namespace {

constexpr uint32_t kCookie = 0x2112A442;
constexpr uint16_t kBindingRequest = 0x0001, kBindingSuccess = 0x0101;
constexpr uint16_t kUsername = 0x0006, kIntegrity = 0x0008, kXorMapped = 0x0020, kUseCandidate = 0x0025,
                   kFingerprint = 0x8028, kPriority = 0x0024, kIceControlling = 0x802A;

void attr(Bytes& m, uint16_t type, std::span<const uint8_t> v) {
    const size_t o = m.size();
    m.resize(o + 4 + ((v.size() + 3) & ~size_t(3)));
    put_u16(&m[o], type);
    put_u16(&m[o + 2], uint16_t(v.size()));
    if (!v.empty()) std::memcpy(&m[o + 4], v.data(), v.size());
}

// MESSAGE-INTEGRITY then FINGERPRINT, each computed with the header length covering itself.
void seal(Bytes& m, std::string_view password) {
    put_u16(&m[2], uint16_t(m.size() - 20 + 24));
    const auto mac = hmac_sha1({reinterpret_cast<const uint8_t*>(password.data()), password.size()}, m);
    attr(m, kIntegrity, mac);
    put_u16(&m[2], uint16_t(m.size() - 20 + 8));
    uint8_t fp[4];
    put_u32(fp, crc32(m.data(), m.size()) ^ 0x5354554e);
    attr(m, kFingerprint, fp);
}

Bytes header(uint16_t type, const std::array<uint8_t, 12>& txid) {
    Bytes m(20);
    put_u16(&m[0], type);
    put_u32(&m[4], kCookie);
    std::memcpy(&m[8], txid.data(), 12);
    return m;
}

}  // namespace

std::optional<Request> parse_binding_request(const uint8_t* p, size_t n) {
    if (n < 20 || get_u16(p) != kBindingRequest || get_u32(p + 4) != kCookie) return std::nullopt;
    const size_t len = get_u16(p + 2);
    if (len % 4 != 0 || 20 + len != n) return std::nullopt;
    Request r;
    std::memcpy(r.txid.data(), p + 8, 12);
    size_t off = 20;
    while (off + 4 <= n) {
        const uint16_t type = get_u16(p + off);
        const size_t alen = get_u16(p + off + 2);
        if (off + 4 + alen > n) return std::nullopt;
        if (type == kUsername) r.username.assign(reinterpret_cast<const char*>(p + off + 4), alen);
        else if (type == kUseCandidate) r.use_candidate = true;
        else if (type == kIntegrity && alen == 20 && !r.has_integrity) {
            r.has_integrity = true;
            r.integrity_off = off;
        }
        off += 4 + ((alen + 3) & ~size_t(3));
    }
    return r;
}

bool integrity_ok(const uint8_t* p, size_t n, const Request& req, std::string_view password) {
    if (!req.has_integrity || req.integrity_off + 24 > n) return false;
    Bytes m(p, p + req.integrity_off);
    put_u16(&m[2], uint16_t(req.integrity_off - 20 + 24));  // the length as if the message ended at this attribute
    const auto mac = hmac_sha1({reinterpret_cast<const uint8_t*>(password.data()), password.size()}, m);
    uint8_t d = 0;
    for (size_t i = 0; i < 20; ++i) d |= uint8_t(mac[i] ^ p[req.integrity_off + 4 + i]);
    return d == 0;
}

Bytes binding_response(const Request& req, const sockaddr* from, std::string_view password) {
    Bytes m = header(kBindingSuccess, req.txid);
    if (from->sa_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(from);
        uint8_t v[8] = {0, 1};
        put_u16(v + 2, uint16_t(ntohs(a->sin_port) ^ (kCookie >> 16)));
        put_u32(v + 4, ntohl(a->sin_addr.s_addr) ^ kCookie);
        attr(m, kXorMapped, v);
    } else if (from->sa_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(from);
        uint8_t v[20] = {0, 2};
        put_u16(v + 2, uint16_t(ntohs(a->sin6_port) ^ (kCookie >> 16)));
        uint8_t mask[16];
        put_u32(mask, kCookie);
        std::memcpy(mask + 4, req.txid.data(), 12);
        for (int i = 0; i < 16; ++i) v[4 + i] = uint8_t(a->sin6_addr.s6_addr[i] ^ mask[i]);
        attr(m, kXorMapped, v);
    }
    seal(m, password);
    return m;
}

Bytes binding_request(const std::array<uint8_t, 12>& txid, std::string_view username, std::string_view password,
                      bool use_candidate) {
    Bytes m = header(kBindingRequest, txid);
    attr(m, kUsername, {reinterpret_cast<const uint8_t*>(username.data()), username.size()});
    const uint8_t prio[4] = {0x6e, 0x00, 0x1e, 0xff}, tie[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    attr(m, kPriority, prio);
    attr(m, kIceControlling, tie);
    if (use_candidate) attr(m, kUseCandidate, {});
    seal(m, password);
    return m;
}

}  // namespace stun

// --- SDP ------------------------------------------------------------------------------

namespace sdp {
namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.remove_suffix(1);
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    return s;
}
bool starts(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = char(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

}  // namespace

std::optional<Offer> parse_offer(std::string_view sdp, int profile_idc) {
    Offer o;
    struct Video {
        std::map<int, std::string> codec, fmtp;
        std::map<int, bool> nack, pli;
        std::vector<int> order;
    } v;
    bool in_video = false, seen_video = false;
    size_t i = 0;
    while (i < sdp.size()) {
        size_t e = sdp.find('\n', i);
        if (e == std::string_view::npos) e = sdp.size();
        const std::string_view line = trim(sdp.substr(i, e - i));
        i = e + 1;
        if (line.size() < 2 || line[1] != '=') continue;
        const std::string_view val = line.substr(2);
        if (line[0] == 'm') {  // m=video 9 UDP/TLS/RTP/SAVPF 96 97 ...
            Offer::Section s;
            const size_t a = val.find(' '), b = val.find(' ', a + 1), c = val.find(' ', b + 1);
            if (a == std::string_view::npos || b == std::string_view::npos || c == std::string_view::npos)
                return std::nullopt;
            s.kind = std::string(val.substr(0, a));
            s.proto = std::string(val.substr(b + 1, c - b - 1));
            s.fmts = std::string(val.substr(c + 1));
            in_video = s.kind == "video" && !seen_video;
            if (in_video) {
                seen_video = true;
                size_t k = 0;
                while (k < s.fmts.size()) {
                    v.order.push_back(std::atoi(s.fmts.c_str() + k));
                    k = s.fmts.find(' ', k);
                    if (k == std::string::npos) break;
                    ++k;
                }
            }
            o.sections.push_back(std::move(s));
            continue;
        }
        if (line[0] != 'a') continue;
        if (starts(val, "ice-ufrag:")) {
            if (o.ufrag.empty() || in_video) o.ufrag = std::string(val.substr(10));
        } else if (starts(val, "ice-pwd:")) {
            if (o.pwd.empty() || in_video) o.pwd = std::string(val.substr(8));
        } else if (starts(lower(val.substr(0, 20)), "fingerprint:sha-256 ")) {
            if (o.fingerprint.empty() || in_video) {
                o.fingerprint = std::string(trim(val.substr(20)));
                for (char& ch : o.fingerprint) ch = char(std::toupper(static_cast<unsigned char>(ch)));
            }
        } else if (starts(val, "mid:") && !o.sections.empty()) {
            o.sections.back().mid = std::string(val.substr(4));
            if (in_video) o.video_mid = o.sections.back().mid;
        } else if (in_video && starts(val, "rtpmap:")) {
            const size_t sp = val.find(' ');
            if (sp != std::string_view::npos)
                v.codec[std::atoi(std::string(val.substr(7, sp - 7)).c_str())] = lower(val.substr(sp + 1));
        } else if (in_video && starts(val, "fmtp:")) {
            const size_t sp = val.find(' ');
            if (sp != std::string_view::npos)
                v.fmtp[std::atoi(std::string(val.substr(5, sp - 5)).c_str())] = std::string(val.substr(sp + 1));
        } else if (in_video && starts(val, "rtcp-fb:")) {
            const size_t sp = val.find(' ');
            if (sp == std::string_view::npos) continue;
            const int pt = std::atoi(std::string(val.substr(8, sp - 8)).c_str());
            const std::string_view fb = trim(val.substr(sp + 1));
            if (fb == "nack") v.nack[pt] = true;
            if (fb == "nack pli") v.pli[pt] = true;
        } else if (in_video && starts(val, "extmap:")) {
            const size_t sp = val.find(' ');
            if (sp != std::string_view::npos &&
                trim(val.substr(sp + 1)) == "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay") {
                const int id = std::atoi(std::string(val.substr(7, sp - 7)).c_str());
                if (id >= 1 && id <= 14) o.playout_delay_id = id;  // one-byte header extensions only
            }
        }
    }
    // Choose among the H.264 payload types with packetization-mode=1: the stream's own profile if it
    // was offered, else constrained baseline, else the first.
    auto profile_of = [&](int pt) -> std::string {
        const std::string f = lower(v.fmtp[pt]);
        const size_t k = f.find("profile-level-id=");
        return k == std::string::npos ? "" : f.substr(k + 17, 6);
    };
    char want[3];
    std::snprintf(want, sizeof want, "%02x", profile_idc & 0xff);
    int best = -1, score = -1;
    for (int pt : v.order) {
        if (!starts(v.codec[pt], "h264/")) continue;
        if (lower(v.fmtp[pt]).find("packetization-mode=1") == std::string::npos) continue;
        const std::string prof = profile_of(pt);
        int sc = 0;
        if (profile_idc && prof.substr(0, 2) == want) sc = 3;
        else if (prof.substr(0, 4) == "42e0") sc = 2;
        else if (prof.substr(0, 2) == "42") sc = 1;
        if (sc > score) best = pt, score = sc;
    }
    if (best < 0 || o.ufrag.empty() || o.pwd.empty() || o.fingerprint.empty()) return std::nullopt;
    o.pt = best;
    o.fmtp = v.fmtp[best];
    o.nack = v.nack[best];
    o.pli = v.pli[best];
    return o;
}

std::string answer(const Offer& o, const Local& l) {
    std::string s = "v=0\r\no=- " + std::to_string(l.ssrc) + " 2 IN IP4 " + l.ip + "\r\ns=jrt\r\nt=0 0\r\n";
    s += "a=group:BUNDLE " + o.video_mid + "\r\na=ice-lite\r\n";
    bool video_done = false;
    for (const auto& sec : o.sections) {
        const std::string first_fmt = sec.fmts.substr(0, sec.fmts.find(' '));
        if (sec.kind != "video" || video_done || sec.mid != o.video_mid) {  // refused: port 0
            s += "m=" + sec.kind + " 0 " + sec.proto + " " + first_fmt + "\r\nc=IN IP4 0.0.0.0\r\na=mid:" + sec.mid +
                 "\r\na=inactive\r\n";
            continue;
        }
        video_done = true;
        const std::string pt = std::to_string(o.pt);
        s += "m=video 9 " + sec.proto + " " + pt + "\r\nc=IN IP4 0.0.0.0\r\na=rtcp:9 IN IP4 0.0.0.0\r\n";
        s += "a=ice-ufrag:" + l.ufrag + "\r\na=ice-pwd:" + l.pwd + "\r\na=fingerprint:sha-256 " + l.fingerprint +
             "\r\na=setup:passive\r\na=mid:" + sec.mid + "\r\na=sendonly\r\na=rtcp-mux\r\n";
        s += "a=rtpmap:" + pt + " H264/90000\r\n";
        if (o.nack) s += "a=rtcp-fb:" + pt + " nack\r\n";
        if (o.pli) s += "a=rtcp-fb:" + pt + " nack pli\r\n";
        if (!o.fmtp.empty()) s += "a=fmtp:" + pt + " " + o.fmtp + "\r\n";
        if (o.playout_delay_id)
            s += "a=extmap:" + std::to_string(o.playout_delay_id) +
                 " http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n";
        s += "a=msid:jrt jrt-video\r\na=ssrc:" + std::to_string(l.ssrc) + " cname:jrt\r\n";
        s += "a=candidate:1 1 udp 2130706431 " + l.ip + " " + std::to_string(l.port) + " typ host\r\n";
        s += "a=end-of-candidates\r\n";
    }
    return s;
}

}  // namespace sdp

// --- RTP out -------------------------------------------------------------------------------

RtpOut Packetizer::packet(uint32_t ts, bool marker, std::span<const uint8_t> a, std::span<const uint8_t> b) {
    RtpOut out;
    const size_t ext = ext_id_ ? 8 : 0;
    out.data.resize(12 + ext + a.size() + b.size());
    uint8_t* p = out.data.data();
    p[0] = uint8_t(0x80 | (ext_id_ ? 0x10 : 0));
    p[1] = uint8_t((marker ? 0x80 : 0) | (pt_ & 0x7f));
    put_u16(p + 2, seq_);
    put_u32(p + 4, ts);
    put_u32(p + 8, ssrc_);
    if (ext_id_) {  // RFC 8285 one-byte form: playout-delay min = max = 0: render as soon as decoded
        put_u16(p + 12, 0xBEDE);
        put_u16(p + 14, 1);
        p[16] = uint8_t((ext_id_ << 4) | 2);
        p[17] = p[18] = p[19] = 0;
    }
    if (!a.empty()) std::memcpy(p + 12 + ext, a.data(), a.size());
    if (!b.empty()) std::memcpy(p + 12 + ext + a.size(), b.data(), b.size());
    out.seq = seq_++;
    ++packets_;
    octets_ += uint32_t(a.size() + b.size());
    return out;
}

std::vector<RtpOut> Packetizer::packetize(const uint8_t* au, size_t n, uint32_t rtp_ts) {
    std::vector<RtpOut> out;
    std::vector<h264::Nal> nals;
    for (const auto& nal : h264::split(au, n)) {
        if (nal.len == 0 || nal.type == h264::kAud || nal.type == 12) continue;
        nals.push_back(nal);
    }
    for (size_t k = 0; k < nals.size(); ++k) {
        const uint8_t* p = au + nals[k].off;
        const size_t len = nals[k].len;
        const bool last_nal = k + 1 == nals.size();
        if (len <= max_) {
            out.push_back(packet(rtp_ts, last_nal, {p, len}));
            continue;
        }
        const uint8_t ind = uint8_t((p[0] & 0xE0) | 28);  // FU-A: F and NRI from the NAL, type 28
        size_t off = 1;
        while (off < len) {
            const size_t chunk = std::min(max_ - 2, len - off);
            const bool first = off == 1, last = off + chunk == len;
            const uint8_t hdr[2] = {ind, uint8_t((first ? 0x80 : 0) | (last ? 0x40 : 0) | (p[0] & 0x1F))};
            out.push_back(packet(rtp_ts, last && last_nal, hdr, {p + off, chunk}));
            off += chunk;
        }
    }
    return out;
}

// --- RTCP -------------------------------------------------------------------------------------

namespace rtcp {

uint64_t ntp_from_unix_ms(int64_t ms) {
    const uint64_t sec = uint64_t(ms / 1000) + 2208988800ull;
    const uint64_t frac = (uint64_t(ms % 1000) << 32) / 1000;
    return (sec << 32) | frac;
}

Bytes sender_report(uint32_t ssrc, uint64_t ntp, uint32_t rtp_ts, uint32_t packets, uint32_t octets,
                    std::string_view cname) {
    Bytes m(28);
    m[0] = 0x80;
    m[1] = 200;
    put_u16(&m[2], 6);
    put_u32(&m[4], ssrc);
    put_u64(&m[8], ntp);
    put_u32(&m[16], rtp_ts);
    put_u32(&m[20], packets);
    put_u32(&m[24], octets);
    const size_t n = std::min<size_t>(cname.size(), 255);
    const size_t item = 4 + 2 + n + 1;                 // ssrc, type+len, text, end marker
    const size_t padded = (item + 3) & ~size_t(3);
    const size_t o = m.size();
    m.resize(o + 4 + padded, 0);
    m[o] = 0x81;
    m[o + 1] = 202;
    put_u16(&m[o + 2], uint16_t(padded / 4));
    put_u32(&m[o + 4], ssrc);
    m[o + 8] = 1;
    m[o + 9] = uint8_t(n);
    std::memcpy(&m[o + 10], cname.data(), n);
    return m;
}

Feedback parse(const uint8_t* p, size_t n) {
    Feedback f;
    while (n >= 4) {
        if ((p[0] >> 6) != 2) break;
        const size_t len = (size_t(get_u16(p + 2)) + 1) * 4;
        if (len > n) break;
        const int fmt = p[0] & 0x1f, pt = p[1];
        if (pt == 205 && fmt == 1) {  // generic NACK: (PID, BLP) pairs after the two SSRCs
            for (size_t o = 12; o + 4 <= len; o += 4) {
                const uint16_t pid = get_u16(p + o), blp = get_u16(p + o + 2);
                f.nacks.push_back(pid);
                for (int b = 0; b < 16; ++b)
                    if (blp & (1u << b)) f.nacks.push_back(uint16_t(pid + b + 1));
            }
        } else if (pt == 206 && (fmt == 1 || fmt == 4)) {  // PLI, FIR
            f.keyframe = true;
        } else if ((pt == 201 || pt == 200) && fmt >= 1) {  // first report block
            const size_t o = pt == 201 ? 8 : 28;
            if (o + 24 <= len) {
                f.has_rr = true;
                f.fraction_lost = p[o + 4];
                const uint32_t lost24 = (uint32_t(p[o + 5]) << 16) | (uint32_t(p[o + 6]) << 8) | p[o + 7];
                f.lost_total = int32_t(lost24 << 8) >> 8;  // 24-bit signed
                f.jitter = get_u32(p + o + 12);
            }
        }
        p += len;
        n -= len;
    }
    return f;
}

}  // namespace rtcp

}  // namespace jrt::rtc
