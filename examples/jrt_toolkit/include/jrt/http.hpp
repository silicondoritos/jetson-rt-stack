// =============================================================================
// jrt/http.hpp   small HTTP/1.1 helpers for the relay's media endpoints
// =============================================================================
// Response heads with explicit Content-Length (no chunking), keep-alive and
// CORS for the media routes, and strict parsers for the only object names the
// relay serves (init-K.mp4, seg-N.m4s, part-N.I.m4s, stream names). Anything
// that does not parse exactly is a 404: no path ever reaches the filesystem
// unless it went through ws::sanitize_path or a recorder-index lookup.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "jrt/ws.hpp"

namespace jrt::http {

const char* reason(int code);

struct Head {
    int code = 200;
    std::string_view content_type = "text/plain";
    size_t content_length = 0;
    bool keep_alive = true;
    bool cors = false;
    std::string_view cache = "no-store";  // Cache-Control
    std::string_view extra;               // further header lines, each ending in CRLF
};
std::string head(const Head& h);

std::optional<uint64_t> parse_u64(std::string_view s);
// Stream names: 1..64 of [A-Za-z0-9_-]; they become URL and file-name segments.
bool valid_stream_name(std::string_view s);

struct ObjectName {
    enum Kind { None, Init, Segment, Part, Playlist, Master, Mpd } kind = None;
    uint64_t a = 0;  // init id / msn
    uint64_t b = 0;  // part index
};
ObjectName parse_object(std::string_view file);

// Value of a cookie ("" if absent).
std::string cookie(const ws::HttpRequest& r, std::string_view name);
// Whether the client asked to close after this response (HTTP/1.1 default is keep-alive).
bool wants_close(const ws::HttpRequest& r);

}  // namespace jrt::http
