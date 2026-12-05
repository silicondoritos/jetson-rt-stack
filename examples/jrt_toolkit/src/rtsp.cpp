#include "jrt/rtsp.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>

#include "jrt/bytes.hpp"

namespace jrt::rtsp {
namespace {

std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = char(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

bool iprefix(std::string_view s, std::string_view p) {
    if (s.size() < p.size()) return false;
    for (size_t i = 0; i < p.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(p[i])))
            return false;
    return true;
}

// key="value" or key=value from a comma-separated challenge / fmtp list.
std::string param(std::string_view s, std::string_view key, char sep = ',') {
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == sep || s[i] == '\t')) ++i;
        const size_t eq = s.find('=', i);
        if (eq == std::string_view::npos) break;
        const std::string_view k = trim(s.substr(i, eq - i));
        size_t v0 = eq + 1, v1;
        if (v0 < s.size() && s[v0] == '"') {
            ++v0;
            v1 = s.find('"', v0);
            if (v1 == std::string_view::npos) v1 = s.size();
            i = v1 + 1;
        } else {
            v1 = s.find(sep, v0);
            if (v1 == std::string_view::npos) v1 = s.size();
            i = v1;
        }
        if (lower(k) == key) return std::string(trim(s.substr(v0, v1 - v0)));
    }
    return {};
}

// --- MD5 (RFC 1321), for Digest authentication only ---------------------------
struct Md5 {
    uint32_t a = 0x67452301, b = 0xefcdab89, c = 0x98badcfe, d = 0x10325476;
    void block(const uint8_t* p) {
        static constexpr uint32_t K[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
            0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
            0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
            0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
            0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
            0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
            0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
            0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
        static constexpr int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                      5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                      4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                      6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
        uint32_t m[16];
        for (int i = 0; i < 16; ++i)
            m[i] = uint32_t(p[i * 4]) | (uint32_t(p[i * 4 + 1]) << 8) | (uint32_t(p[i * 4 + 2]) << 16) |
                   (uint32_t(p[i * 4 + 3]) << 24);
        uint32_t A = a, B = b, C = c, D = d;
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g;
            if (i < 16) f = (B & C) | (~B & D), g = i;
            else if (i < 32) f = (D & B) | (~D & C), g = (5 * i + 1) % 16;
            else if (i < 48) f = B ^ C ^ D, g = (3 * i + 5) % 16;
            else f = C ^ (B | ~D), g = (7 * i) % 16;
            const uint32_t x = A + f + K[i] + m[g];
            A = D;
            D = C;
            C = B;
            B += (x << S[i]) | (x >> (32 - S[i]));
        }
        a += A;
        b += B;
        c += C;
        d += D;
    }
};

}  // namespace

std::string md5_hex(std::string_view data) {
    Md5 h;
    std::vector<uint8_t> buf(data.begin(), data.end());
    const uint64_t bits = uint64_t(data.size()) * 8;
    buf.push_back(0x80);
    while (buf.size() % 64 != 56) buf.push_back(0);
    for (int i = 0; i < 8; ++i) buf.push_back(uint8_t(bits >> (8 * i)));
    for (size_t i = 0; i < buf.size(); i += 64) h.block(buf.data() + i);
    char out[33];
    const uint32_t w[4] = {h.a, h.b, h.c, h.d};
    for (int i = 0; i < 16; ++i) std::snprintf(out + i * 2, 3, "%02x", unsigned((w[i / 4] >> (8 * (i % 4))) & 0xff));
    return std::string(out, 32);
}

std::vector<uint8_t> base64_decode(std::string_view s) {
    std::vector<uint8_t> out;
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : s) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+' || ch == '-') v = 62;
        else if (ch == '/' || ch == '_') v = 63;
        else if (ch == '=') break;
        else continue;
        acc = (acc << 6) | uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(uint8_t(acc >> bits));
        }
    }
    return out;
}

std::optional<Url> parse_url(std::string_view s) {
    if (!iprefix(s, "rtsp://")) return std::nullopt;
    std::string_view rest = s.substr(7);
    const size_t slash = rest.find('/');
    std::string_view authority = rest.substr(0, slash);
    const std::string_view path = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
    Url u;
    if (const size_t at = authority.rfind('@'); at != std::string_view::npos) {  // a password may contain '@'
        const std::string_view cred = authority.substr(0, at);
        authority.remove_prefix(at + 1);
        const size_t colon = cred.find(':');
        u.user = std::string(cred.substr(0, colon));
        if (colon != std::string_view::npos) u.pass = std::string(cred.substr(colon + 1));
    }
    std::string_view host = authority, port;
    if (!authority.empty() && authority.front() == '[') {  // [v6]:port
        const size_t close = authority.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return std::nullopt;
            port = authority.substr(close + 2);
        }
    } else if (const size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
        host = authority.substr(0, colon);
        port = authority.substr(colon + 1);
    }
    if (host.empty()) return std::nullopt;
    if (!port.empty()) {
        unsigned v = 0;
        const auto r = std::from_chars(port.data(), port.data() + port.size(), v);
        if (r.ec != std::errc{} || r.ptr != port.data() + port.size() || v == 0 || v > 65535) return std::nullopt;
        u.port = uint16_t(v);
    }
    u.host = std::string(host);
    u.request = "rtsp://" + std::string(authority) + std::string(path);
    return u;
}

long parse_response(const uint8_t* p, size_t n, Response& out) {
    const std::string_view s(reinterpret_cast<const char*>(p), n);
    const size_t end = s.find("\r\n\r\n");
    if (end == std::string_view::npos) return n > 16 * 1024 ? -1 : 0;
    const std::string_view head = s.substr(0, end);
    size_t line_end = head.find("\r\n");
    const std::string_view status = head.substr(0, line_end);
    if (!iprefix(status, "RTSP/1.") || status.size() < 12) return -1;
    out = Response{};
    out.code = std::atoi(std::string(status.substr(9, 3)).c_str());
    if (out.code < 100 || out.code > 599) return -1;
    while (line_end != std::string_view::npos) {
        const size_t b = line_end + 2;
        line_end = head.find("\r\n", b);
        const std::string_view line = head.substr(b, line_end == std::string_view::npos ? head.size() - b : line_end - b);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string key = lower(trim(line.substr(0, colon)));
        const std::string val(trim(line.substr(colon + 1)));
        // Several WWW-Authenticate lines (Digest and Basic): keep Digest.
        if (key == "www-authenticate" && out.headers.count(key) && !iprefix(val, "digest")) continue;
        out.headers[key] = val;
    }
    size_t body = 0;
    if (auto it = out.headers.find("content-length"); it != out.headers.end()) {
        const auto r = std::from_chars(it->second.data(), it->second.data() + it->second.size(), body);
        if (r.ec != std::errc{} || body > 256 * 1024) return -1;
    }
    if (n < end + 4 + body) return 0;
    out.body.assign(s.substr(end + 4, body));
    return long(end + 4 + body);
}

namespace {

std::string resolve(std::string_view base, std::string_view control) {
    if (control.empty() || control == "*") return std::string(base);
    if (iprefix(control, "rtsp://")) return std::string(control);
    std::string b(base);
    if (!b.empty() && b.back() != '/') b += '/';
    return b + std::string(control);
}

}  // namespace

std::optional<VideoTrack> parse_sdp(std::string_view sdp, std::string_view base) {
    std::string session_base(base);
    std::optional<VideoTrack> cur, found;
    std::string cur_control;
    bool cur_h264 = false, in_media = false;
    auto close_media = [&] {
        if (cur && cur_h264 && !found) {
            cur->control = resolve(session_base, cur_control);
            found = std::move(cur);
        }
        cur.reset();
        cur_control.clear();
        cur_h264 = false;
    };
    size_t i = 0;
    while (i < sdp.size()) {
        size_t e = sdp.find('\n', i);
        if (e == std::string_view::npos) e = sdp.size();
        const std::string_view line = trim(sdp.substr(i, e - i));
        i = e + 1;
        if (line.size() < 2 || line[1] != '=') continue;
        const std::string_view v = line.substr(2);
        if (line[0] == 'm') {
            close_media();
            in_media = true;
            if (iprefix(v, "video ")) {
                cur = VideoTrack{};
                const size_t proto = v.find("RTP/");  // "video 0 RTP/AVP 96": the first payload type listed
                if (proto != std::string_view::npos) {
                    const size_t pt0 = v.find(' ', proto);
                    if (pt0 != std::string_view::npos) cur->pt = std::atoi(std::string(v.substr(pt0 + 1)).c_str());
                }
            }
        } else if (line[0] == 'a') {
            if (iprefix(v, "control:")) {
                const std::string_view c = trim(v.substr(8));
                if (!in_media) {
                    if (iprefix(c, "rtsp://")) session_base = std::string(c);
                } else if (cur) {
                    cur_control = std::string(c);
                }
            } else if (cur && iprefix(v, "rtpmap:")) {
                const std::string_view r = v.substr(7);  // "96 H264/90000"
                const size_t sp = r.find(' ');
                if (sp != std::string_view::npos && std::atoi(std::string(r.substr(0, sp)).c_str()) == cur->pt) {
                    const std::string_view enc = trim(r.substr(sp + 1));
                    cur_h264 = iprefix(enc, "h264/");
                    if (const size_t sl = enc.find('/'); sl != std::string_view::npos)
                        cur->clock_rate = uint32_t(std::atoi(std::string(enc.substr(sl + 1)).c_str()));
                }
            } else if (cur && iprefix(v, "fmtp:")) {
                const std::string_view r = v.substr(5);
                const size_t sp = r.find(' ');
                if (sp == std::string_view::npos || std::atoi(std::string(r.substr(0, sp)).c_str()) != cur->pt) continue;
                const std::string sets = param(r.substr(sp + 1), "sprop-parameter-sets", ';');
                size_t a = 0;
                while (a <= sets.size() && !sets.empty()) {
                    size_t b = sets.find(',', a);
                    if (b == std::string::npos) b = sets.size();
                    const auto nal = base64_decode(std::string_view(sets).substr(a, b - a));
                    if (!nal.empty()) {
                        static constexpr uint8_t sc[4] = {0, 0, 0, 1};
                        cur->param_sets.insert(cur->param_sets.end(), sc, sc + 4);
                        cur->param_sets.insert(cur->param_sets.end(), nal.begin(), nal.end());
                    }
                    a = b + 1;
                }
            }
        }
    }
    close_media();
    return found;
}

std::string authorization(std::string_view challenge, std::string_view method, std::string_view uri,
                          std::string_view user, std::string_view pass, uint32_t nc, std::string_view cnonce) {
    if (iprefix(challenge, "basic")) {
        const std::string cred = std::string(user) + ":" + std::string(pass);
        static constexpr char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string b64;
        for (size_t i = 0; i < cred.size(); i += 3) {
            const uint32_t v = (uint32_t(uint8_t(cred[i])) << 16) |
                               (i + 1 < cred.size() ? uint32_t(uint8_t(cred[i + 1])) << 8 : 0) |
                               (i + 2 < cred.size() ? uint32_t(uint8_t(cred[i + 2])) : 0);
            b64 += tbl[(v >> 18) & 63];
            b64 += tbl[(v >> 12) & 63];
            b64 += i + 1 < cred.size() ? tbl[(v >> 6) & 63] : '=';
            b64 += i + 2 < cred.size() ? tbl[v & 63] : '=';
        }
        return "Basic " + b64;
    }
    if (!iprefix(challenge, "digest")) return {};
    const std::string_view c = challenge.substr(6);
    const std::string realm = param(c, "realm"), nonce = param(c, "nonce"), opaque = param(c, "opaque");
    const std::string qop_list = lower(param(c, "qop")), algorithm = lower(param(c, "algorithm"));
    if (!algorithm.empty() && algorithm != "md5") return {};
    const std::string ha1 = md5_hex(std::string(user) + ":" + realm + ":" + std::string(pass));
    const std::string ha2 = md5_hex(std::string(method) + ":" + std::string(uri));
    std::string out = "Digest username=\"" + std::string(user) + "\", realm=\"" + realm + "\", nonce=\"" + nonce +
                      "\", uri=\"" + std::string(uri) + "\"";
    if (qop_list.find("auth") != std::string::npos) {  // RFC 2617 s3.2.2.1
        char ncs[9];
        std::snprintf(ncs, sizeof ncs, "%08x", nc);
        const std::string resp =
            md5_hex(ha1 + ":" + nonce + ":" + ncs + ":" + std::string(cnonce) + ":auth:" + ha2);
        out += ", response=\"" + resp + "\", qop=auth, nc=" + ncs + ", cnonce=\"" + std::string(cnonce) + "\"";
    } else {  // RFC 2069 form, what most cameras use
        out += ", response=\"" + md5_hex(ha1 + ":" + nonce + ":" + ha2) + "\"";
    }
    if (!opaque.empty()) out += ", opaque=\"" + opaque + "\"";
    return out;
}

std::optional<SenderReport> parse_sender_report(const uint8_t* p, size_t n) {
    while (n >= 8) {
        if ((p[0] >> 6) != 2) return std::nullopt;
        const size_t len = (size_t(get_u16(p + 2)) + 1) * 4;
        if (len > n) return std::nullopt;
        if (p[1] == 200 && len >= 28) return SenderReport{get_u64(p + 8), get_u32(p + 16), get_u32(p + 4)};
        p += len;
        n -= len;
    }
    return std::nullopt;
}

const char* to_string(Client::State s) {
    switch (s) {
        case Client::State::Idle: return "idle";
        case Client::State::Options: return "options";
        case Client::State::Describe: return "describe";
        case Client::State::Setup: return "setup";
        case Client::State::Play: return "play";
        case Client::State::Playing: return "playing";
        case Client::State::Failed: return "failed";
    }
    return "?";
}

void Client::fail(std::string why) {
    state_ = State::Failed;
    error_ = std::move(why);
}

void Client::request(std::string_view method, const std::string& uri, std::string_view extra) {
    last_method_ = std::string(method);
    last_uri_ = uri;
    last_extra_ = std::string(extra);
    out_ += std::string(method) + " " + uri + " RTSP/1.0\r\nCSeq: " + std::to_string(++cseq_) +
            "\r\nUser-Agent: jrt/" JRT_VERSION "\r\n";
    if (!session_.empty()) out_ += "Session: " + session_ + "\r\n";
    if (!challenge_.empty()) {
        char cn[17];
        std::snprintf(cn, sizeof cn, "%08x%08x", cseq_ * 2654435761u, uint32_t(reinterpret_cast<uintptr_t>(this)));
        const std::string a = authorization(challenge_, method, uri, url_.user, url_.pass, ++nc_, cn);
        if (!a.empty()) out_ += "Authorization: " + a + "\r\n";
    }
    out_ += std::string(extra) + "\r\n";
}

void Client::start(int64_t now_ns) {
    state_ = State::Options;
    base_ = url_.request;
    next_keepalive_ = now_ns;
    request("OPTIONS", url_.request);
}

std::string Client::teardown() {
    if (session_.empty() || state_ == State::Failed) return {};
    request("TEARDOWN", base_);
    return take_output();
}

void Client::tick(int64_t now_ns) {
    if (state_ != State::Playing || now_ns < next_keepalive_ || keepalive_pending_) return;
    next_keepalive_ = now_ns + int64_t(std::max(1.0, timeout_s_ / 2) * 1e9);
    keepalive_pending_ = true;
    request(get_parameter_ ? "GET_PARAMETER" : "OPTIONS", base_);
}

void Client::feed(const uint8_t* p, size_t n, int64_t now_ns) {
    in_.insert(in_.end(), p, p + n);
    size_t off = 0;
    while (state_ != State::Failed && off < in_.size()) {
        const uint8_t* d = in_.data() + off;
        const size_t left = in_.size() - off;
        if (d[0] == '$') {  // interleaved binary data: '$' channel length(16) payload
            if (left < 4) break;
            const size_t len = get_u16(d + 2);
            if (left < 4 + len) break;
            if (d[1] == 0) {
                ++rtp_packets_;
                on_rtp_(d + 4, len);
            } else if (d[1] == 1) {
                if (auto sr = parse_sender_report(d + 4, len)) sr_ = sr;
            }
            off += 4 + len;
            continue;
        }
        if (left >= 5 && std::memcmp(d, "RTSP/", 5) != 0) {
            // A request from the server (rare: ANNOUNCE, a keep-alive OPTIONS) or garbage. A request has
            // no body we care about: skip its head. Anything without a head end soon is a framing error.
            const std::string_view s(reinterpret_cast<const char*>(d), left);
            const size_t end = s.find("\r\n\r\n");
            if (end == std::string_view::npos) {
                if (left > 16 * 1024 || !std::isupper(d[0])) return fail("lost framing on the RTSP connection");
                break;
            }
            off += end + 4;
            continue;
        }
        Response r;
        const long used = parse_response(d, left, r);
        if (used == 0) break;
        if (used < 0) return fail("malformed RTSP response");
        off += size_t(used);
        on_response(r, now_ns);
    }
    in_.erase(in_.begin(), in_.begin() + long(off));
}

void Client::on_response(const Response& r, int64_t now_ns) {
    auto hdr = [&](const char* k) {
        auto it = r.headers.find(k);
        return it == r.headers.end() ? std::string() : it->second;
    };
    if (r.code == 401) {
        const std::string ch = hdr("www-authenticate");
        if (auth_tried_ || ch.empty() || url_.user.empty())
            return fail(url_.user.empty() ? "the camera wants a user and password (rtsp://user:pass@host/...)"
                                          : "the camera refused the user or password");
        auth_tried_ = true;
        challenge_ = ch;
        nc_ = 0;
        const std::string m = last_method_, u = last_uri_, x = last_extra_;  // request() overwrites the members
        return request(m, u, x);
    }
    if (state_ == State::Playing) {  // keep-alive answers; a stale nonce shows as 401 above
        keepalive_pending_ = false;
        if (r.code == 454) fail("session expired on the camera");
        return;
    }
    if (r.code < 200 || r.code >= 300)
        return fail(std::string(to_string(state_)) + " refused with status " + std::to_string(r.code));
    auth_tried_ = false;  // the nonce may be renewed later; allow one retry per request again
    switch (state_) {
        case State::Options:
            get_parameter_ = hdr("public").find("GET_PARAMETER") != std::string::npos;
            state_ = State::Describe;
            return request("DESCRIBE", url_.request, "Accept: application/sdp\r\n");
        case State::Describe: {
            if (std::string b = hdr("content-base"); !b.empty()) base_ = b;
            else if (std::string l = hdr("content-location"); !l.empty()) base_ = l;
            track_ = parse_sdp(r.body, base_);
            if (!track_) return fail("no H.264 video track in the camera's SDP");
            state_ = State::Setup;
            return request("SETUP", track_->control, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n");
        }
        case State::Setup: {
            const std::string s = hdr("session");  // "id;timeout=60"
            session_ = s.substr(0, s.find(';'));
            if (session_.empty()) return fail("SETUP answered without a Session");
            if (const size_t t = lower(s).find("timeout="); t != std::string::npos)
                timeout_s_ = std::clamp(std::atof(s.c_str() + t + 8), 2.0, 3600.0);
            if (lower(hdr("transport")).find("interleaved") == std::string::npos)
                return fail("the camera did not accept RTP over the RTSP connection");
            state_ = State::Play;
            return request("PLAY", base_, "Range: npt=0.000-\r\n");
        }
        case State::Play:
            state_ = State::Playing;
            next_keepalive_ = now_ns + int64_t(std::max(1.0, timeout_s_ / 2) * 1e9);
            return;
        default: return;
    }
}

}  // namespace jrt::rtsp
