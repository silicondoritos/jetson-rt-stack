// RTSP client: hashes against published vectors, URL/SDP/response parsing, and the
// whole dialogue with a scripted camera (Digest auth, interleaved RTP, keep-alive).
#include <string>
#include <vector>

#include "jrt/bytes.hpp"
#include "jrt/rtsp.hpp"
#include "jrt_test.hpp"

using namespace jrt;

namespace {

const uint8_t* u8(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }

std::string interleaved(uint8_t ch, const std::string& payload) {
    std::string f = "$";
    f += char(ch);
    f += char(payload.size() >> 8);
    f += char(payload.size() & 0xff);
    return f + payload;
}

const char* kSdp =
    "v=0\r\no=- 1 1 IN IP4 10.0.0.9\r\ns=cam\r\na=control:*\r\n"
    "m=audio 0 RTP/AVP 0\r\na=control:trackID=9\r\n"
    "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 packetization-mode=1; profile-level-id=42C01F; sprop-parameter-sets=Z0LAH9oBQBbsBEAAAAMAQAAADIPGDKg=,aM4PyA==\r\n"
    "a=control:trackID=1\r\n";

}  // namespace

JRT_TEST(rtsp_md5_rfc1321_vectors) {
    CHECK_EQ(rtsp::md5_hex(""), std::string("d41d8cd98f00b204e9800998ecf8427e"));
    CHECK_EQ(rtsp::md5_hex("abc"), std::string("900150983cd24fb0d6963f7d28e17f72"));
    CHECK_EQ(rtsp::md5_hex("12345678901234567890123456789012345678901234567890123456789012345678901234567890"),
             std::string("57edf4a22be3c955ac49da2e2107b67a"));
}

JRT_TEST(rtsp_digest_rfc2617_example) {
    const std::string ch =
        "Digest realm=\"testrealm@host.com\", qop=\"auth,auth-int\", "
        "nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\", opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"";
    const std::string a = rtsp::authorization(ch, "GET", "/dir/index.html", "Mufasa", "Circle Of Life", 1, "0a4f113b");
    CHECK(a.find("response=\"6629fae49393a05397450978507c4ef1\"") != std::string::npos);
    CHECK(a.find("nc=00000001") != std::string::npos);
    CHECK(a.find("opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"") != std::string::npos);
    // No qop (RFC 2069 form, what most cameras send); the value is from Python's hashlib.
    const std::string b = rtsp::authorization("Digest realm=\"testrealm@host.com\", nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\"",
                                              "GET", "/dir/index.html", "Mufasa", "Circle Of Life", 1, "x");
    CHECK(b.find("response=\"670fd8c2df070c60b045671b8b24ff02\"") != std::string::npos);
    CHECK(b.find("qop") == std::string::npos);
    CHECK_EQ(rtsp::authorization("Basic realm=\"x\"", "GET", "/", "Aladdin", "open sesame", 1, ""),
             std::string("Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ=="));
    CHECK(rtsp::authorization("Digest realm=\"x\", nonce=\"n\", algorithm=SHA-256", "GET", "/", "u", "p", 1, "").empty());
    CHECK(rtsp::authorization("Negotiate", "GET", "/", "u", "p", 1, "").empty());
}

JRT_TEST(rtsp_url) {
    auto u = rtsp::parse_url("rtsp://admin:p@ss:w0rd@192.168.1.64:8554/Streaming/Channels/101?x=1");
    CHECK(u.has_value());
    CHECK_EQ(u->user, std::string("admin"));
    CHECK_EQ(u->pass, std::string("p@ss:w0rd"));
    CHECK_EQ(u->host, std::string("192.168.1.64"));
    CHECK_EQ(int(u->port), 8554);
    CHECK_EQ(u->request, std::string("rtsp://192.168.1.64:8554/Streaming/Channels/101?x=1"));  // no credentials
    u = rtsp::parse_url("RTSP://cam.local");
    CHECK(u && u->port == 554 && u->request == "rtsp://cam.local");
    u = rtsp::parse_url("rtsp://[fe80::1]:554/s");
    CHECK(u && u->host == "fe80::1");
    CHECK(!rtsp::parse_url("http://x/"));
    CHECK(!rtsp::parse_url("rtsp://host:99999/"));
    CHECK(!rtsp::parse_url("rtsp:///path"));
}

JRT_TEST(rtsp_sdp_picks_h264_track) {
    auto t = rtsp::parse_sdp(kSdp, "rtsp://10.0.0.9/live/");
    CHECK(t.has_value());
    CHECK_EQ(t->pt, 96);
    CHECK_EQ(t->clock_rate, 90000u);
    CHECK_EQ(t->control, std::string("rtsp://10.0.0.9/live/trackID=1"));
    // Annex-B SPS (type 7) then PPS (type 8)
    CHECK(t->param_sets.size() > 12);
    CHECK_EQ(int(t->param_sets[3]), 1);
    CHECK_EQ(int(t->param_sets[4] & 0x1f), 7);
    const size_t pps = t->param_sets.size() - 4;
    CHECK_EQ(int(t->param_sets[pps] & 0x1f), 8);
    // Base without a trailing slash, absolute control, session-level control
    t = rtsp::parse_sdp("m=video 0 RTP/AVP 97\r\na=rtpmap:97 H264/90000\r\na=control:track1\r\n", "rtsp://h/s");
    CHECK(t && t->control == "rtsp://h/s/track1" && t->param_sets.empty());
    t = rtsp::parse_sdp("a=control:rtsp://h/base/\r\nm=video 0 RTP/AVP 96\na=rtpmap:96 H264/90000\na=control:rtsp://h/abs\n", "rtsp://h/s");
    CHECK(t && t->control == "rtsp://h/abs");
    t = rtsp::parse_sdp("a=control:rtsp://h/base/\r\nm=video 0 RTP/AVP 96\na=rtpmap:96 H264/90000\na=control:t\n", "rtsp://h/s");
    CHECK(t && t->control == "rtsp://h/base/t");
    CHECK(!rtsp::parse_sdp("m=video 0 RTP/AVP 96\r\na=rtpmap:96 H265/90000\r\n", "rtsp://h/s"));
    CHECK(!rtsp::parse_sdp("m=audio 0 RTP/AVP 0\r\n", "rtsp://h/s"));
}

JRT_TEST(rtsp_response_parsing) {
    rtsp::Response r;
    const std::string full = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nContent-Length: 5\r\nX-A:  b \r\n\r\nhelloEXTRA";
    CHECK_EQ(rtsp::parse_response(u8(full), full.size(), r), long(full.size() - 5));
    CHECK_EQ(r.code, 200);
    CHECK_EQ(r.body, std::string("hello"));
    CHECK_EQ(r.headers["x-a"], std::string("b"));
    CHECK_EQ(rtsp::parse_response(u8(full), 20, r), 0L);                 // head incomplete
    CHECK_EQ(rtsp::parse_response(u8(full), full.size() - 8, r), 0L);    // body incomplete
    const std::string bad = "HTTP/1.1 200 OK\r\n\r\n";
    CHECK_EQ(rtsp::parse_response(u8(bad), bad.size(), r), -1L);
    const std::string two = "RTSP/1.0 401 Unauthorized\r\nWWW-Authenticate: Digest realm=\"a\", nonce=\"b\"\r\n"
                            "WWW-Authenticate: Basic realm=\"a\"\r\n\r\n";
    CHECK(rtsp::parse_response(u8(two), two.size(), r) > 0);
    CHECK(r.headers["www-authenticate"].rfind("Digest", 0) == 0);
}

JRT_TEST(rtsp_sender_report) {
    uint8_t rr[8] = {0x80, 201, 0, 1, 0, 0, 0, 1};
    uint8_t sr[28] = {0x80, 200, 0, 6};
    put_u32(sr + 4, 0xAABBCCDD);
    put_u64(sr + 8, 0x0102030405060708ull);
    put_u32(sr + 16, 90000);
    std::vector<uint8_t> comp(rr, rr + 8);
    comp.insert(comp.end(), sr, sr + 28);
    const auto got = rtsp::parse_sender_report(comp.data(), comp.size());
    CHECK(got.has_value());
    CHECK_EQ(got->ntp, 0x0102030405060708ull);
    CHECK_EQ(got->rtp_ts, 90000u);
    CHECK_EQ(got->ssrc, 0xAABBCCDDu);
    CHECK(!rtsp::parse_sender_report(rr, 8));
    CHECK(!rtsp::parse_sender_report(sr, 20));
}

// The whole session against a scripted camera, with every reply delivered one byte at a time.
JRT_TEST(rtsp_client_dialogue_with_digest) {
    std::vector<std::string> rtp;
    rtsp::Client c(*rtsp::parse_url("rtsp://admin:secret@1@cam.test:554/stream1"),
                   [&](const uint8_t* p, size_t n) { rtp.emplace_back(reinterpret_cast<const char*>(p), n); });
    int64_t now = 1'000'000'000;
    auto feed = [&](const std::string& s) {
        for (char ch : s) c.feed(reinterpret_cast<const uint8_t*>(&ch), 1, now);
    };
    c.start(now);
    std::string q = c.take_output();
    CHECK(q.rfind("OPTIONS rtsp://cam.test:554/stream1 RTSP/1.0\r\nCSeq: 1\r\n", 0) == 0);
    CHECK(q.find("secret") == std::string::npos);  // credentials never travel in the URL
    feed("RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, GET_PARAMETER, TEARDOWN\r\n\r\n");
    q = c.take_output();
    CHECK(q.rfind("DESCRIBE ", 0) == 0);
    CHECK(q.find("Accept: application/sdp") != std::string::npos);
    CHECK(q.find("Authorization") == std::string::npos);

    feed("RTSP/1.0 401 Unauthorized\r\nCSeq: 2\r\nWWW-Authenticate: Digest realm=\"IP Camera\", nonce=\"abc123\"\r\n\r\n");
    q = c.take_output();
    CHECK(q.rfind("DESCRIBE ", 0) == 0);
    CHECK(q.find("CSeq: 3") != std::string::npos);
    CHECK(q.find("response=\"7c8c7a5b604daf1631fb2db9ba396b8d\"") != std::string::npos);  // hashlib
    CHECK(q.find("Accept: application/sdp") != std::string::npos);                          // the retry is whole

    const std::string sdp = kSdp;
    feed("RTSP/1.0 200 OK\r\nCSeq: 3\r\nContent-Base: rtsp://cam.test:554/stream1/\r\nContent-Type: application/sdp\r\n"
         "Content-Length: " + std::to_string(sdp.size()) + "\r\n\r\n" + sdp);
    q = c.take_output();
    CHECK(q.rfind("SETUP rtsp://cam.test:554/stream1/trackID=1 RTSP/1.0", 0) == 0);
    CHECK(q.find("Transport: RTP/AVP/TCP;unicast;interleaved=0-1") != std::string::npos);
    CHECK(q.find("Authorization: Digest") != std::string::npos);  // every later request is signed

    feed("RTSP/1.0 200 OK\r\nCSeq: 4\r\nSession: 12345678;timeout=10\r\n"
         "Transport: RTP/AVP/TCP;unicast;interleaved=0-1;ssrc=1\r\n\r\n");
    q = c.take_output();
    CHECK(q.rfind("PLAY rtsp://cam.test:554/stream1/ RTSP/1.0", 0) == 0);
    CHECK(q.find("Session: 12345678\r\n") != std::string::npos);
    CHECK_NEAR(c.session_timeout_s(), 10.0, 1e-9);

    // Media may start before the PLAY response; RTCP on channel 1; a server request in between.
    uint8_t sr[28] = {0x80, 200, 0, 6};
    put_u64(sr + 8, 0x1122334455667788ull);
    put_u32(sr + 16, 4242);
    feed(interleaved(0, "first-packet"));
    CHECK(c.state() == rtsp::Client::State::Play);
    feed("RTSP/1.0 200 OK\r\nCSeq: 5\r\nRTP-Info: url=x;seq=1\r\n\r\n");
    CHECK(c.state() == rtsp::Client::State::Playing);
    feed(interleaved(1, std::string(reinterpret_cast<const char*>(sr), sizeof sr)));
    feed("OPTIONS * RTSP/1.0\r\nCSeq: 9\r\n\r\n");
    feed(interleaved(0, std::string("second\0packet", 13)));
    feed(interleaved(2, "audio we never asked for"));
    CHECK_EQ(rtp.size(), size_t(2));
    CHECK_EQ(rtp[0], std::string("first-packet"));
    CHECK_EQ(rtp[1].size(), size_t(13));
    CHECK(c.sender_report() && c.sender_report()->rtp_ts == 4242u);
    CHECK(c.track() && c.track()->pt == 96);

    // Keep-alive at half the timeout, once per interval, never two outstanding.
    c.tick(now + 4'000'000'000);
    CHECK(!c.has_output());
    now += 5'100'000'000;
    c.tick(now);
    q = c.take_output();
    CHECK(q.rfind("GET_PARAMETER rtsp://cam.test:554/stream1/ RTSP/1.0", 0) == 0);
    c.tick(now + 6'000'000'000);
    CHECK(!c.has_output());  // still waiting for the answer
    feed("RTSP/1.0 200 OK\r\nCSeq: 6\r\n\r\n");
    c.tick(now + 6'000'000'000);
    CHECK(c.has_output());
    (void)c.take_output();
    CHECK(c.teardown().rfind("TEARDOWN ", 0) == 0);
}

JRT_TEST(rtsp_client_failures_are_explained) {
    auto run = [](const char* url, const std::vector<std::string>& replies) {
        rtsp::Client c(*rtsp::parse_url(url), [](const uint8_t*, size_t) {});
        c.start(0);
        for (const auto& r : replies) c.feed(u8(r), r.size(), 0);
        return std::string(c.state() == rtsp::Client::State::Failed ? c.error() : "ok");
    };
    const std::string ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\n\r\n";
    const std::string unauth = "RTSP/1.0 401 Unauthorized\r\nWWW-Authenticate: Digest realm=\"r\", nonce=\"n\"\r\n\r\n";
    CHECK(run("rtsp://cam/s", {ok, unauth}).find("user and password") != std::string::npos);
    CHECK(run("rtsp://u:bad@cam/s", {ok, unauth, unauth}).find("refused the user or password") != std::string::npos);
    CHECK(run("rtsp://cam/s", {ok, "RTSP/1.0 404 Not Found\r\n\r\n"}).find("404") != std::string::npos);
    const std::string hevc = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H265/90000\r\n";
    CHECK(run("rtsp://cam/s", {ok, "RTSP/1.0 200 OK\r\nContent-Length: " + std::to_string(hevc.size()) + "\r\n\r\n" + hevc})
              .find("no H.264") != std::string::npos);
    const std::string sdp = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n";
    const std::string desc = "RTSP/1.0 200 OK\r\nContent-Length: " + std::to_string(sdp.size()) + "\r\n\r\n" + sdp;
    CHECK(run("rtsp://cam/s", {ok, desc, "RTSP/1.0 200 OK\r\nSession: 1\r\nTransport: RTP/AVP;unicast;client_port=5000-5001\r\n\r\n"})
              .find("did not accept RTP over the RTSP connection") != std::string::npos);
    CHECK(run("rtsp://cam/s", {ok, desc, "RTSP/1.0 461 Unsupported Transport\r\n\r\n"}).find("461") != std::string::npos);
    CHECK(run("rtsp://cam/s", {"\x01\x02garbage that is not RTSP at all"}).find("framing") != std::string::npos);
}
