// Relay HTTP helpers: the object-name and stream-name parsers are the only
// gate between a URL and the packager or the recording directory, so they are
// tested for what they refuse as much as for what they accept.
#include <string>

#include "jrt/http.hpp"
#include "jrt_test.hpp"

using namespace jrt;
using O = http::ObjectName;

JRT_TEST(http_object_names_parse_exactly) {
    CHECK(http::parse_object("index.m3u8").kind == O::Playlist);
    CHECK(http::parse_object("master.m3u8").kind == O::Master);
    CHECK(http::parse_object("manifest.mpd").kind == O::Mpd);
    auto i = http::parse_object("init-3.mp4");
    CHECK(i.kind == O::Init && i.a == 3);
    auto s = http::parse_object("seg-1234.m4s");
    CHECK(s.kind == O::Segment && s.a == 1234);
    auto p = http::parse_object("part-77.4.m4s");
    CHECK(p.kind == O::Part && p.a == 77 && p.b == 4);
    for (const char* bad : {"", "index.m3u", "seg-.m4s", "seg--1.m4s", "seg-+1.m4s", "seg-1.m4s.bak", "seg-1x.m4s",
                            "part-1.m4s", "part-1..m4s", "part-1.2.3.m4s", "part-1.100000.m4s", "init-.mp4",
                            "init-1.m4s", "../seg-1.m4s", "seg-99999999999999999999.m4s", "SEG-1.m4s"})
        CHECK(http::parse_object(bad).kind == O::None);
}

JRT_TEST(http_u64_and_stream_names) {
    CHECK(http::parse_u64("0") == 0u);
    CHECK(http::parse_u64("18446744073709551615").has_value() == false);  // 20 digits: refused by length
    CHECK(http::parse_u64("9999999999999999999") == 9999999999999999999ull);
    for (const char* bad : {"", "-1", "+1", " 1", "1 ", "0x10", "1e3"}) CHECK(!http::parse_u64(bad));
    CHECK(http::valid_stream_name("cam-01_A"));
    CHECK(http::valid_stream_name(std::string(64, 'a')));
    CHECK(!http::valid_stream_name(std::string(65, 'a')));
    for (const char* bad : {"", ".", "..", "a/b", "a.b", "a b", "cam%2f", "\xc3\xa9"}) CHECK(!http::valid_stream_name(bad));
}

JRT_TEST(http_cookie_and_connection) {
    ws::HttpRequest r;
    CHECK(http::cookie(r, "jrt_t").empty());
    r.headers["cookie"] = "a=1; jrt_t=s3cret;b=2";
    CHECK_EQ(http::cookie(r, "jrt_t"), std::string("s3cret"));
    CHECK_EQ(http::cookie(r, "b"), std::string("2"));
    CHECK(http::cookie(r, "jrt").empty());  // a prefix is not a match
    CHECK(!http::wants_close(r));
    r.headers["connection"] = "Keep-Alive";
    CHECK(!http::wants_close(r));
    r.headers["connection"] = "Close";
    CHECK(http::wants_close(r));
}

JRT_TEST(http_head_has_length_and_cors) {
    http::Head h;
    h.code = 404;
    h.content_length = 12;
    h.cors = true;
    h.keep_alive = false;
    const std::string s = http::head(h);
    CHECK(s.rfind("HTTP/1.1 404 Not Found\r\n", 0) == 0);
    CHECK(s.find("Content-Length: 12\r\n") != std::string::npos);
    CHECK(s.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    CHECK(s.find("Connection: close\r\n\r\n") != std::string::npos);
    CHECK(s.size() >= 4 && s.substr(s.size() - 4) == "\r\n\r\n");
}
