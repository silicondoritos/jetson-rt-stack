// Deterministic robustness sweep over every parser that sees network or IPC
// input. Run under `make sanitize` this catches out-of-bounds reads, overflow
// and UB on hostile bytes; here it asserts only "no crash, sane results".
#include <random>
#include <string>
#include <vector>

#include "jrt/h264.hpp"
#include "jrt/json.hpp"
#include "jrt/rtp.hpp"
#include "jrt/stamp.hpp"
#include "jrt/vision/objects.hpp"
#include "jrt/wire.hpp"
#include "jrt/ws.hpp"
#include "jrt_test.hpp"

using namespace jrt;

namespace {
std::vector<uint8_t> rnd(std::mt19937& g, size_t max_len, bool biased) {
    std::uniform_int_distribution<size_t> len(0, max_len);
    std::uniform_int_distribution<int> byte(0, 255), small(0, 3);
    std::vector<uint8_t> v(len(g));
    for (auto& b : v) b = uint8_t(biased && small(g) == 0 ? small(g) : byte(g));  // many 0x00/0x01: start codes
    return v;
}
}  // namespace

JRT_TEST(fuzz_wire_reader) {
    std::mt19937 g{1};
    for (int i = 0; i < 3000; ++i) {
        wire::Reader r(true);
        auto v = rnd(g, 300, false);
        if (i % 3 == 0 && v.size() >= 4) {  // valid magic + version to get past the first checks
            v[0] = 'J'; v[1] = 'R'; v[2] = 'T'; v[3] = '1';
            if (v.size() > 4) v[4] = 1;
        }
        r.feed(v.data(), v.size());
        wire::Frame f;
        for (int k = 0; k < 4 && r.next(f) == wire::Status::Ok; ++k) CHECK(f.payload.size() == f.h.len);
    }
}

JRT_TEST(fuzz_rtp_and_depacketizer) {
    std::mt19937 g{2};
    size_t emitted = 0;
    rtp::H264Depacketizer d([&](std::vector<uint8_t>&& au, const h264::AuInfo&, uint32_t, bool) {
        emitted += au.size() > 0;
    });
    for (int i = 0; i < 20000; ++i) {
        auto v = rnd(g, 200, true);
        if (v.size() >= 1) v[0] = uint8_t((v[0] & 0x3F) | 0x80);  // version 2 so parse() mostly succeeds
        rtp::Packet p;
        if (rtp::parse(v.data(), v.size(), p)) {
            CHECK(p.payload + p.len <= v.data() + v.size());
            d.push(p);
        }
    }
    CHECK(d.stats().packets > 0);
    (void)emitted;
}

JRT_TEST(fuzz_annexb_assembler_and_split) {
    std::mt19937 g{3};
    size_t total = 0;
    h264::AuAssembler as([&](std::vector<uint8_t>&& au, const h264::AuInfo&) { total += au.size(); });
    for (int i = 0; i < 3000; ++i) {
        auto v = rnd(g, 400, true);
        as.feed(v.data(), v.size());
        for (const auto& n : h264::split(v.data(), v.size())) CHECK(n.off + n.len <= v.size());
        (void)h264::codec_string_from_au(v.data(), v.size());
    }
    as.flush();
    CHECK(total > 0);
}

JRT_TEST(fuzz_ws_and_http) {
    std::mt19937 g{4};
    for (int i = 0; i < 5000; ++i) {
        auto v = rnd(g, 200, false);
        ws::Frame f;
        size_t used = 0;
        if (ws::parse_client_frame(v.data(), v.size(), 1024, f, used) == ws::Parse::Ok) CHECK(used <= v.size());
        ws::HttpRequest r;
        std::string s(v.begin(), v.end());
        if (i % 2) s = "GET /" + s + " HTTP/1.1\r\nA: b\r\n\r\n";
        const long n = ws::parse_http_request(s.data(), s.size(), 8192, r);
        CHECK(n <= long(s.size()));
        const std::string p = ws::sanitize_path(r.path);
        CHECK(p.find("..") == std::string::npos);
    }
}

JRT_TEST(fuzz_json_and_detections) {
    std::mt19937 g{5};
    const std::string alphabet = "{}[]\":,0123456789.-eE truefalsnul\\u\"box\"dets\"w\"h";
    std::uniform_int_distribution<size_t> pick(0, alphabet.size() - 1), len(0, 120);
    for (int i = 0; i < 20000; ++i) {
        std::string s;
        const size_t n = len(g);
        for (size_t k = 0; k < n; ++k) s += alphabet[pick(g)];
        (void)json::parse(s);
        (void)vision::parse_detections(s);
    }
    CHECK(true);
}

JRT_TEST(fuzz_stamp_decoder_on_noise) {
    std::mt19937 g{6};
    std::uniform_int_distribution<int> b(0, 255);
    int false_positive = 0;
    for (int i = 0; i < 200; ++i) {
        std::vector<uint8_t> img(320 * 40);
        for (auto& p : img) p = uint8_t(b(g) > 127 ? 230 : 20);  // harsh binary noise
        if (stamp::decode(img.data(), 320, 320, 40)) ++false_positive;
    }
    CHECK_EQ(false_positive, 0);
}
