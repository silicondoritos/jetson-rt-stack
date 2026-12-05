#include <cstring>
#include <string>

#include "jrt/json.hpp"
#include "jrt/ws.hpp"
#include "jrt_test.hpp"

using namespace jrt;

namespace {
std::string hex(const std::array<uint8_t, 20>& d) {
    static const char* h = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) {
        s += h[b >> 4];
        s += h[b & 15];
    }
    return s;
}
}  // namespace

JRT_TEST(sha1_vectors) {
    CHECK_EQ(hex(ws::sha1("", 0)), std::string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
    CHECK_EQ(hex(ws::sha1("abc", 3)), std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
    const std::string two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK_EQ(hex(ws::sha1(two.data(), two.size())), std::string("84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
}

JRT_TEST(base64_vectors) {
    auto b = [](const char* s) { return ws::base64(reinterpret_cast<const uint8_t*>(s), std::strlen(s)); };
    CHECK_EQ(b(""), std::string(""));
    CHECK_EQ(b("f"), std::string("Zg=="));
    CHECK_EQ(b("fo"), std::string("Zm8="));
    CHECK_EQ(b("foo"), std::string("Zm9v"));
    CHECK_EQ(b("foobar"), std::string("Zm9vYmFy"));
}

JRT_TEST(ws_accept_key_rfc6455_example) {
    CHECK_EQ(ws::accept_key("dGhlIHNhbXBsZSBub25jZQ=="), std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
}

JRT_TEST(http_request_parse_and_upgrade) {
    const std::string req =
        "GET /ws?t=s3cret&x=1 HTTP/1.1\r\nHost: a\r\nUpgrade: websocket\r\n"
        "Connection: keep-alive, Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\nEXTRA";
    ws::HttpRequest r;
    const long n = ws::parse_http_request(req.data(), req.size(), 8192, r);
    CHECK_EQ(n, long(req.size() - 5));
    CHECK_EQ(r.method, std::string("GET"));
    CHECK_EQ(r.path, std::string("/ws"));
    CHECK_EQ(ws::query_param(r.query, "t"), std::string("s3cret"));
    CHECK_EQ(ws::query_param(r.query, "missing"), std::string(""));
    CHECK(ws::is_websocket_upgrade(r));
    CHECK_EQ(r.headers["sec-websocket-version"], std::string("13"));

    ws::HttpRequest plain;
    const std::string get = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
    CHECK(ws::parse_http_request(get.data(), get.size(), 8192, plain) > 0);
    CHECK(!ws::is_websocket_upgrade(plain));
    CHECK_EQ(ws::parse_http_request(get.data(), 10, 8192, plain), 0L);
    const std::string bad = "NONSENSE\r\n\r\n";
    CHECK_EQ(ws::parse_http_request(bad.data(), bad.size(), 8192, plain), -1L);
    const std::string huge(10000, 'a');
    CHECK_EQ(ws::parse_http_request(huge.data(), huge.size(), 8192, plain), -1L);
}

JRT_TEST(static_path_sanitizer) {
    CHECK_EQ(ws::sanitize_path("/"), std::string("index.html"));
    CHECK_EQ(ws::sanitize_path("/viewer.js"), std::string("viewer.js"));
    CHECK_EQ(ws::sanitize_path("/sub/a-b_c.css"), std::string("sub/a-b_c.css"));
    CHECK_EQ(ws::sanitize_path("/sub/"), std::string("sub/index.html"));
    CHECK_EQ(ws::sanitize_path("/../etc/passwd"), std::string(""));
    CHECK_EQ(ws::sanitize_path("/a/../../b"), std::string(""));
    CHECK_EQ(ws::sanitize_path("/.git/config"), std::string(""));
    CHECK_EQ(ws::sanitize_path("//etc/passwd"), std::string(""));
    CHECK_EQ(ws::sanitize_path("/%2e%2e/x"), std::string(""));
    CHECK_EQ(ws::sanitize_path("/a\\b"), std::string(""));
    CHECK_EQ(ws::sanitize_path("relative"), std::string(""));
}

JRT_TEST(ws_frames) {
    uint8_t h[10];
    CHECK_EQ(ws::frame_header(ws::kBinary, 125, h), size_t(2));
    CHECK_EQ(int(h[0]), 0x82);
    CHECK_EQ(int(h[1]), 125);
    CHECK_EQ(ws::frame_header(ws::kBinary, 126, h), size_t(4));
    CHECK_EQ(int(h[1]), 126);
    CHECK_EQ(ws::frame_header(ws::kBinary, 70000, h), size_t(10));
    CHECK_EQ(int(h[1]), 127);

    // A masked client binary frame "hello" (RFC 6455 s5.7 mask example).
    const uint8_t masked[] = {0x82, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58};
    ws::Frame f;
    size_t used = 0;
    CHECK(ws::parse_client_frame(masked, sizeof masked, 1024, f, used) == ws::Parse::Ok);
    CHECK_EQ(used, sizeof masked);
    CHECK_EQ(int(f.opcode), int(ws::kBinary));
    CHECK_EQ(std::string(f.payload.begin(), f.payload.end()), std::string("Hello"));
    CHECK(ws::parse_client_frame(masked, 5, 1024, f, used) == ws::Parse::NeedMore);
    const uint8_t unmasked[] = {0x82, 0x01, 0x00};
    CHECK(ws::parse_client_frame(unmasked, 3, 1024, f, used) == ws::Parse::Error);
    const uint8_t fragmented[] = {0x02, 0x81, 0, 0, 0, 0, 0};
    CHECK(ws::parse_client_frame(fragmented, sizeof fragmented, 1024, f, used) == ws::Parse::Error);
    CHECK(ws::parse_client_frame(masked, sizeof masked, 3, f, used) == ws::Parse::Error);  // too big
}

JRT_TEST(json_parse_and_reject) {
    auto v = json::parse(R"({"a":[1,2.5,-3e2,true,false,null],"s":"x\"yé😀","o":{}})");
    CHECK(v.has_value());
    if (!v) return;
    const json::Value* a = v->get("a");
    CHECK(a && a->is_array() && a->arr.size() == 6);
    CHECK_NEAR(a->arr[2].num, -300, 1e-9);
    CHECK_EQ(v->get("s")->str, std::string("x\"y\xC3\xA9\xF0\x9F\x98\x80"));
    CHECK(!json::parse("{\"a\":1,}"));
    CHECK(!json::parse("[1 2]"));
    CHECK(!json::parse("01"));
    CHECK(!json::parse("{\"a\":1} x"));
    CHECK(!json::parse("\"\x01\""));
    CHECK(!json::parse(std::string(40, '[') + std::string(40, ']')));  // too deep
    CHECK_EQ(json::escape("a\"b\n"), std::string("\"a\\\"b\\n\""));
}
