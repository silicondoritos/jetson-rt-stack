#include "jrt/ws.hpp"

#include <cctype>
#include <cstring>

#include "jrt/bytes.hpp"

namespace jrt::ws {
namespace {

inline uint32_t rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }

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

bool header_has_token(const HttpRequest& r, const char* name, const char* token) {
    auto it = r.headers.find(name);
    if (it == r.headers.end()) return false;
    const std::string v = lower(it->second);
    size_t pos = 0;
    while (pos <= v.size()) {
        size_t comma = v.find(',', pos);
        if (comma == std::string::npos) comma = v.size();
        if (trim(std::string_view(v).substr(pos, comma - pos)) == token) return true;
        pos = comma + 1;
    }
    return false;
}

}  // namespace

std::array<uint8_t, 20> sha1(const void* data, size_t n) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<uint8_t> m(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + n);
    const uint64_t bits = uint64_t(n) * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; --i) m.push_back(uint8_t(bits >> (8 * i)));
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = get_u32(&m[off + 4 * size_t(i)]);
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::array<uint8_t, 20> out{};
    for (int i = 0; i < 5; ++i) put_u32(&out[4 * size_t(i)], h[i]);
    return out;
}

std::string base64(const uint8_t* p, size_t n) {
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t(p[i]) << 16) | (i + 1 < n ? uint32_t(p[i + 1]) << 8 : 0) |
                           (i + 2 < n ? uint32_t(p[i + 2]) : 0);
        o += tbl[(v >> 18) & 63];
        o += tbl[(v >> 12) & 63];
        o += i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        o += i + 2 < n ? tbl[v & 63] : '=';
    }
    return o;
}

std::string accept_key(std::string_view client_key) {
    std::string s(trim(client_key));
    s += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const auto d = sha1(s.data(), s.size());
    return base64(d.data(), d.size());
}

long parse_http_request(const char* p, size_t n, size_t max_head, HttpRequest& out) {
    const std::string_view all(p, n);
    const size_t end = all.find("\r\n\r\n");
    if (end == std::string_view::npos) return n > max_head ? -1 : 0;
    if (end > max_head) return -1;
    std::string_view head = all.substr(0, end);
    size_t eol = head.find("\r\n");
    std::string_view line = head.substr(0, eol);
    const size_t s1 = line.find(' ');
    const size_t s2 = s1 == std::string_view::npos ? s1 : line.find(' ', s1 + 1);
    if (s1 == std::string_view::npos || s2 == std::string_view::npos) return -1;
    if (line.substr(s2 + 1).substr(0, 5) != "HTTP/") return -1;
    out.method = std::string(line.substr(0, s1));
    std::string_view target = line.substr(s1 + 1, s2 - s1 - 1);
    const size_t q = target.find('?');
    out.path = std::string(target.substr(0, q));
    out.query = q == std::string_view::npos ? "" : std::string(target.substr(q + 1));
    out.headers.clear();
    while (eol != std::string_view::npos) {
        const size_t start = eol + 2;
        eol = head.find("\r\n", start);
        std::string_view h = head.substr(start, eol == std::string_view::npos ? head.size() - start
                                                                              : eol - start);
        const size_t colon = h.find(':');
        if (colon == std::string_view::npos || colon == 0) return -1;
        out.headers[lower(trim(h.substr(0, colon)))] = std::string(trim(h.substr(colon + 1)));
    }
    return long(end + 4);
}

bool is_websocket_upgrade(const HttpRequest& r) {
    return r.method == "GET" && header_has_token(r, "upgrade", "websocket") &&
           header_has_token(r, "connection", "upgrade") &&
           r.headers.count("sec-websocket-key") > 0;
}

std::string handshake_response(std::string_view accept) {
    std::string s =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    s += accept;
    s += "\r\n\r\n";
    return s;
}

std::string query_param(std::string_view query, std::string_view key) {
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) amp = query.size();
        std::string_view kv = query.substr(pos, amp - pos);
        const size_t eq = kv.find('=');
        if (kv.substr(0, eq) == key) return eq == std::string_view::npos ? "" : std::string(kv.substr(eq + 1));
        pos = amp + 1;
    }
    return {};
}

std::string sanitize_path(std::string_view url) {
    if (url.empty() || url.front() != '/') return {};
    std::string rel(url.substr(1));
    if (rel.empty()) return "index.html";
    for (char c : rel) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' ||
                        c == '-' || c == '/';
        if (!ok) return {};
    }
    if (rel.back() == '/') rel += "index.html";
    size_t pos = 0;
    while (pos <= rel.size()) {
        size_t sl = rel.find('/', pos);
        if (sl == std::string::npos) sl = rel.size();
        std::string_view seg = std::string_view(rel).substr(pos, sl - pos);
        if (seg.empty() || seg.front() == '.') return {};  // "//", ".", "..", dotfiles
        pos = sl + 1;
    }
    return rel;
}

const char* content_type(std::string_view path) {
    auto ends = [&](std::string_view s) {
        return path.size() >= s.size() && path.substr(path.size() - s.size()) == s;
    };
    if (ends(".html")) return "text/html; charset=utf-8";
    if (ends(".js") || ends(".mjs")) return "text/javascript; charset=utf-8";
    if (ends(".css")) return "text/css; charset=utf-8";
    if (ends(".json")) return "application/json";
    if (ends(".svg")) return "image/svg+xml";
    if (ends(".png")) return "image/png";
    return "application/octet-stream";
}

size_t frame_header(uint8_t opcode, uint64_t len, uint8_t* o) {
    o[0] = uint8_t(0x80 | (opcode & 0x0F));
    if (len < 126) {
        o[1] = uint8_t(len);
        return 2;
    }
    if (len <= 0xFFFF) {
        o[1] = 126;
        put_u16(o + 2, uint16_t(len));
        return 4;
    }
    o[1] = 127;
    put_u64(o + 2, len);
    return 10;
}

Parse parse_client_frame(const uint8_t* p, size_t n, size_t max_payload, Frame& out,
                         size_t& consumed) {
    if (n < 2) return Parse::NeedMore;
    const bool fin = p[0] & 0x80;
    const uint8_t rsv = p[0] & 0x70;
    const uint8_t op = p[0] & 0x0F;
    const bool masked = p[1] & 0x80;
    if (rsv || !masked || !fin || op == kCont) return Parse::Error;
    uint64_t len = p[1] & 0x7F;
    size_t off = 2;
    if (len == 126) {
        if (n < 4) return Parse::NeedMore;
        len = get_u16(p + 2);
        off = 4;
    } else if (len == 127) {
        if (n < 10) return Parse::NeedMore;
        len = get_u64(p + 2);
        off = 10;
    }
    if (op >= 0x8 && len > 125) return Parse::Error;  // control frames are small
    if (len > max_payload) return Parse::Error;
    if (n < off + 4 + len) return Parse::NeedMore;
    const uint8_t* mask = p + off;
    off += 4;
    out.opcode = op;
    out.payload.resize(size_t(len));
    for (size_t i = 0; i < len; ++i) out.payload[i] = p[off + i] ^ mask[i & 3];
    consumed = off + size_t(len);
    return Parse::Ok;
}

}  // namespace jrt::ws
