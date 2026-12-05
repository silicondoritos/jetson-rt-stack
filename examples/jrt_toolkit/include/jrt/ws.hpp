// =============================================================================
// jrt/ws.hpp   minimal HTTP/1.1 + WebSocket (RFC 6455) server primitives
// =============================================================================
// Just enough for the relay to serve the static viewer and upgrade /ws to a
// WebSocket, with no third-party dependency: SHA-1 + base64 for the handshake,
// request-head parsing, server frame headers, and client-frame parsing (client
// frames MUST be masked, RFC 6455 s5.1). Fragmented client messages are not
// supported (browsers do not fragment the small control frames the viewer
// sends); they are reported as an error and the connection is closed.
// =============================================================================
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace jrt::ws {

std::array<uint8_t, 20> sha1(const void* data, size_t n);
std::string base64(const uint8_t* p, size_t n);
std::string accept_key(std::string_view client_key);

struct HttpRequest {
    std::string method, path, query;
    std::map<std::string, std::string> headers;  // names lower-cased
};
// >0: bytes consumed by a complete request head; 0: need more; -1: malformed.
long parse_http_request(const char* p, size_t n, size_t max_head, HttpRequest& out);
bool is_websocket_upgrade(const HttpRequest& r);
std::string handshake_response(std::string_view accept);
std::string query_param(std::string_view query, std::string_view key);

// Map a URL path to a safe relative file path, or "" if it must be refused.
// Only [A-Za-z0-9._-/] is accepted; no "..", no hidden segments, no '%'.
// "/" maps to "index.html".
std::string sanitize_path(std::string_view url_path);
const char* content_type(std::string_view path);

enum Opcode : uint8_t { kCont = 0x0, kText = 0x1, kBinary = 0x2, kClose = 0x8, kPing = 0x9, kPong = 0xA };

// Unmasked, FIN=1 server frame header; returns its length (2, 4 or 10).
size_t frame_header(uint8_t opcode, uint64_t payload_len, uint8_t* out);

struct Frame {
    uint8_t opcode = 0;
    std::vector<uint8_t> payload;
};
enum class Parse { Ok, NeedMore, Error };
Parse parse_client_frame(const uint8_t* p, size_t n, size_t max_payload, Frame& out,
                         size_t& consumed);

}  // namespace jrt::ws
