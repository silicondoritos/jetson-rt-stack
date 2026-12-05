#include "jrt/http.hpp"

#include <cctype>
#include <charconv>
#include <cstdio>

namespace jrt::http {

const char* reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default: return "Error";
    }
}

std::string head(const Head& h) {
    std::string s;
    s.reserve(256);
    char line[96];
    std::snprintf(line, sizeof line, "HTTP/1.1 %d %s\r\n", h.code, reason(h.code));
    s += line;
    s += "Content-Type: ";
    s += h.content_type;
    std::snprintf(line, sizeof line, "\r\nContent-Length: %zu\r\n", h.content_length);
    s += line;
    s += "Cache-Control: ";
    s += h.cache;
    s += "\r\nX-Content-Type-Options: nosniff\r\n";
    if (h.cors) s += "Access-Control-Allow-Origin: *\r\n";
    s += h.extra;
    s += h.keep_alive ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n";
    return s;
}

std::optional<uint64_t> parse_u64(std::string_view s) {
    if (s.empty() || s.size() > 19) return std::nullopt;
    uint64_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
    return v;
}

bool valid_stream_name(std::string_view s) {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    return true;
}

namespace {
bool strip(std::string_view& s, std::string_view prefix, std::string_view suffix) {
    if (s.size() < prefix.size() + suffix.size() || s.substr(0, prefix.size()) != prefix ||
        s.substr(s.size() - suffix.size()) != suffix)
        return false;
    s = s.substr(prefix.size(), s.size() - prefix.size() - suffix.size());
    return true;
}
}  // namespace

ObjectName parse_object(std::string_view f) {
    ObjectName o;
    if (f == "index.m3u8") return {ObjectName::Playlist};
    if (f == "master.m3u8") return {ObjectName::Master};
    if (f == "manifest.mpd") return {ObjectName::Mpd};
    std::string_view s = f;
    if (strip(s, "init-", ".mp4")) {
        if (auto v = parse_u64(s)) return {ObjectName::Init, *v};
        return o;
    }
    s = f;
    if (strip(s, "seg-", ".m4s")) {
        if (auto v = parse_u64(s)) return {ObjectName::Segment, *v};
        return o;
    }
    s = f;
    if (strip(s, "part-", ".m4s")) {
        const size_t dot = s.find('.');
        if (dot == std::string_view::npos) return o;
        auto a = parse_u64(s.substr(0, dot)), b = parse_u64(s.substr(dot + 1));
        if (a && b && *b < 100'000) return {ObjectName::Part, *a, *b};
    }
    return o;
}

std::string cookie(const ws::HttpRequest& r, std::string_view name) {
    auto it = r.headers.find("cookie");
    if (it == r.headers.end()) return {};
    std::string_view c = it->second;
    while (!c.empty()) {
        const size_t semi = c.find(';');
        std::string_view kv = c.substr(0, semi);
        while (!kv.empty() && kv.front() == ' ') kv.remove_prefix(1);
        const size_t eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) return std::string(kv.substr(eq + 1));
        if (semi == std::string_view::npos) break;
        c.remove_prefix(semi + 1);
    }
    return {};
}

bool wants_close(const ws::HttpRequest& r) {
    auto it = r.headers.find("connection");
    if (it == r.headers.end()) return false;
    std::string v = it->second;
    for (char& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return v.find("close") != std::string::npos;
}

}  // namespace jrt::http
