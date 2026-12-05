// Deterministic robustness sweep over every parser that sees network or IPC
// input. Run under `make sanitize` this catches out-of-bounds reads, overflow
// and UB on hostile bytes; here it asserts only "no crash, sane results".
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <random>
#include <string>
#include <vector>

#include "jrt/h264.hpp"
#include "jrt/json.hpp"
#include "jrt/rtp.hpp"
#include "jrt/stamp.hpp"
#include "jrt/vision/objects.hpp"
#include "jrt/webrtc.hpp"
#include "jrt/webrtc_crypto.hpp"
#include "jrt/webrtc_hub.hpp"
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

// The WebRTC port takes datagrams from anyone: STUN, RTCP and (over HTTP) SDP parsers on valid
// messages with random damage, which get much further than noise does.
JRT_TEST(fuzz_webrtc_stun_rtcp_sdp) {
    std::mt19937 g{7};
    std::array<uint8_t, 12> txid{};
    const rtc::Bytes stun = rtc::stun::binding_request(txid, "relayU:browserU", "password", true);
    rtc::Bytes rtcp = {0x81, 0xC9, 0, 7, 0, 0, 0, 1, 0xCA, 0xFE, 0xBA, 0xBE, 0x20, 0xFF, 0xFF, 0xFE, 0, 0, 0x12, 0x34,
                       0, 0, 0, 0x5A, 0, 0, 0, 0, 0, 0, 0, 0,
                       0x81, 0xCD, 0, 3, 0, 0, 0, 1, 0xCA, 0xFE, 0xBA, 0xBE, 0x03, 0xE8, 0xFF, 0xFF,
                       0x81, 0xCE, 0, 2, 0, 0, 0, 1, 0xCA, 0xFE, 0xBA, 0xBE};
    const std::string offer =
        "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96 106\r\na=ice-ufrag:AbCd\r\na=ice-pwd:0123456789abcdefghijklmn\r\n"
        "a=fingerprint:sha-256 AA:BB:CC\r\na=mid:0\r\na=extmap:5 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n"
        "a=rtpmap:106 H264/90000\r\na=rtcp-fb:106 nack pli\r\n"
        "a=fmtp:106 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:1\r\n";
    auto damage = [&](auto v) {
        std::uniform_int_distribution<int> hits(1, 4), byte(0, 255), cut(0, 9);
        for (int k = hits(g); k > 0 && !v.empty(); --k) v[std::uniform_int_distribution<size_t>(0, v.size() - 1)(g)] = char(byte(g));
        if (cut(g) == 0 && !v.empty()) v.resize(std::uniform_int_distribution<size_t>(0, v.size() - 1)(g));
        return v;
    };
    sockaddr_in from{};
    from.sin_family = AF_INET;
    size_t parsed = 0, nacks = 0, offers = 0;
    for (int i = 0; i < 20000; ++i) {
        const rtc::Bytes m = damage(stun);
        if (const auto r = rtc::stun::parse_binding_request(m.data(), m.size())) {
            ++parsed;
            (void)rtc::stun::integrity_ok(m.data(), m.size(), *r, "password");
            const rtc::Bytes resp = rtc::stun::binding_response(*r, reinterpret_cast<const sockaddr*>(&from), "password");
            CHECK(resp.size() >= 20);
        }
        const rtc::Bytes c = damage(rtcp);
        const auto f = rtc::rtcp::parse(c.data(), c.size());
        nacks += f.nacks.size();
        CHECK(f.nacks.size() <= 17 * 8);
        const auto noise = rnd(g, 120, true);
        (void)rtc::stun::parse_binding_request(noise.data(), noise.size());
        (void)rtc::rtcp::parse(noise.data(), noise.size());
        (void)rtc::classify(noise.data(), noise.size());
        if (i % 4 == 0) {
            const std::string o = damage(offer);
            if (const auto po = rtc::sdp::parse_offer(o)) {
                ++offers;
                rtc::sdp::Local l{"u", "p", "F", "127.0.0.1", 1, 2};
                CHECK(!rtc::sdp::answer(*po, l).empty());
            }
        }
    }
    CHECK(parsed > 0 && nacks > 0 && offers > 0);
}

// SRTP receive paths and the hub's socket, fed forged and damaged packets.
JRT_TEST(fuzz_webrtc_srtp_and_hub_datagrams) {
    if (!rtc::crypto_available()) return;
    std::mt19937 g{8};
    const std::vector<uint8_t> key(16, 7), salt(14, 9);
    rtc::Srtp tx(key, salt), rx(key, salt);
    size_t accepted = 0;
    for (int i = 0; i < 3000; ++i) {
        rtc::Bytes pkt = {0x90, 0x60, uint8_t(i >> 8), uint8_t(i), 0, 0, 0, 1, 0xCA, 0xFE, 0xBA, 0xBE,
                          0xBE, 0xDE, 0, 1, 0x52, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8};
        CHECK(tx.protect_rtp(pkt));
        if (i % 2) pkt[std::uniform_int_distribution<size_t>(0, pkt.size() - 1)(g)] ^= 0x10;
        if (i % 7 == 0) pkt.resize(std::uniform_int_distribution<size_t>(0, pkt.size() - 1)(g));
        const bool ok = rx.unprotect_rtp(pkt);
        CHECK_EQ(ok, i % 2 == 0 && i % 7 != 0);  // one flipped bit anywhere is always caught
        accepted += ok;
        auto noise = rnd(g, 80, true);
        (void)rx.unprotect_rtp(noise);
        CHECK(!rx.unprotect_rtcp(noise));
    }
    CHECK(accepted > 0);

    rtc::Hub hub;
    rtc::Hub::Options o;
    o.udp = {"127.0.0.1", 0};
    std::string err;
    CHECK(hub.open(o, err));
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(hub.port());
    inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
    CHECK(connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0);
    std::array<uint8_t, 12> txid{};
    const rtc::Bytes stun = rtc::stun::binding_request(txid, "nobody:x", "password", true);
    for (int i = 0; i < 2000; ++i) {
        auto v = i % 3 == 0 ? stun : rnd(g, 300, true);
        if (i % 3 == 1 && !v.empty()) v[0] = uint8_t(20 + v[0] % 44);    // DTLS range
        if (i % 3 == 2 && !v.empty()) v[0] = uint8_t(128 + v[0] % 64);   // RTP/RTCP range
        if (i % 6 == 0) v[std::uniform_int_distribution<size_t>(0, v.size() - 1)(g)] ^= 0xff;
        (void)send(fd, v.data(), v.size(), 0);
        if (i % 50 == 49) hub.on_readable(1);
    }
    hub.on_readable(1);
    close(fd);
    CHECK_EQ(hub.sessions(), size_t(0));  // nothing unauthenticated creates state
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
