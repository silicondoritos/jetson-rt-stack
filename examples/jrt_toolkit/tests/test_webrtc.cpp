// WebRTC egress: STUN, SDP, the RTP packetizer round-tripped through the depacketizer,
// RTCP feedback, SRTP key derivation against RFC 3711, and a DTLS handshake in memory.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "jrt/bytes.hpp"
#include "jrt/rtp.hpp"
#include "jrt/webrtc.hpp"
#include "jrt/webrtc_crypto.hpp"
#include "jrt/webrtc_hub.hpp"
#include "jrt_test.hpp"

using namespace jrt;

namespace {

rtc::Bytes unhex(const char* s) {
    rtc::Bytes b;
    for (size_t i = 0; s[i] && s[i + 1]; i += 2) b.push_back(uint8_t(std::strtoul(std::string(s + i, 2).c_str(), nullptr, 16)));
    return b;
}
std::string hex(std::span<const uint8_t> b) {
    std::string s;
    char t[3];
    for (uint8_t v : b) {
        std::snprintf(t, sizeof t, "%02X", v);
        s += t;
    }
    return s;
}

// What Chrome offers for addTransceiver('video', {direction: 'recvonly'}), trimmed to the H.264 parts.
const char* kOffer =
    "v=0\r\no=- 46117 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0 1\r\n"
    "a=extmap-allow-mixed\r\na=msid-semantic: WMS\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 104 106 108\r\nc=IN IP4 0.0.0.0\r\na=rtcp:9 IN IP4 0.0.0.0\r\n"
    "a=ice-ufrag:AbCd\r\na=ice-pwd:0123456789abcdefghijklmn\r\na=ice-options:trickle\r\n"
    "a=fingerprint:sha-256 aa:bb:cc:dd:ee:ff:00:11:22:33:44:55:66:77:88:99:aa:bb:cc:dd:ee:ff:00:11:22:33:44:55:66:77:88:99\r\n"
    "a=setup:actpass\r\na=mid:0\r\n"
    "a=extmap:1 urn:ietf:params:rtp-hdrext:toffset\r\n"
    "a=extmap:5 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n"
    "a=recvonly\r\na=rtcp-mux\r\na=rtcp-rsize\r\n"
    "a=rtpmap:96 VP8/90000\r\na=rtcp-fb:96 nack\r\na=rtcp-fb:96 nack pli\r\n"
    "a=rtpmap:97 rtx/90000\r\na=fmtp:97 apt=96\r\n"
    "a=rtpmap:102 H264/90000\r\na=rtcp-fb:102 goog-remb\r\na=rtcp-fb:102 nack\r\na=rtcp-fb:102 nack pli\r\n"
    "a=fmtp:102 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f\r\n"
    "a=rtpmap:103 rtx/90000\r\na=fmtp:103 apt=102\r\n"
    "a=rtpmap:104 H264/90000\r\na=rtcp-fb:104 nack\r\na=rtcp-fb:104 nack pli\r\n"
    "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42e01f\r\n"
    "a=rtpmap:106 H264/90000\r\na=rtcp-fb:106 nack\r\na=rtcp-fb:106 nack pli\r\n"
    "a=fmtp:106 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
    "a=rtpmap:108 H264/90000\r\na=rtcp-fb:108 nack\r\na=rtcp-fb:108 nack pli\r\n"
    "a=fmtp:108 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=64001f\r\n"
    "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\nc=IN IP4 0.0.0.0\r\na=mid:1\r\na=recvonly\r\na=rtpmap:111 opus/48000/2\r\n";

}  // namespace

JRT_TEST(rtc_hmac_sha1_rfc2202) {
    const std::string k1(20, '\x0b'), d1 = "Hi There";
    CHECK_EQ(hex(rtc::hmac_sha1({reinterpret_cast<const uint8_t*>(k1.data()), k1.size()},
                                {reinterpret_cast<const uint8_t*>(d1.data()), d1.size()})),
             std::string("B617318655057264E28BC0B6FB378C8EF146BE00"));
    const std::string k2 = "Jefe", d2 = "what do ya want for nothing?";
    CHECK_EQ(hex(rtc::hmac_sha1({reinterpret_cast<const uint8_t*>(k2.data()), k2.size()},
                                {reinterpret_cast<const uint8_t*>(d2.data()), d2.size()})),
             std::string("EFFCDF6AE5EB2FA2D27416D5F184DF9C259A7C79"));
    const std::string k3(80, '\xaa'), d3 = "Test Using Larger Than Block-Size Key - Hash Key First";
    CHECK_EQ(hex(rtc::hmac_sha1({reinterpret_cast<const uint8_t*>(k3.data()), k3.size()},
                                {reinterpret_cast<const uint8_t*>(d3.data()), d3.size()})),
             std::string("AA4AE5E15272D00E95705637CE8A3B55ED402112"));
}

JRT_TEST(rtc_demux_first_byte) {
    const uint8_t stun[] = {0x00, 0x01}, dtls[] = {22, 0xfe}, rtp[] = {0x80, 96}, junk[] = {0x47};
    CHECK(rtc::classify(stun, 2) == rtc::Demux::Stun);
    CHECK(rtc::classify(dtls, 2) == rtc::Demux::Dtls);
    CHECK(rtc::classify(rtp, 2) == rtc::Demux::Rtp);
    CHECK(rtc::classify(junk, 1) == rtc::Demux::Unknown);
    CHECK(rtc::classify(junk, 0) == rtc::Demux::Unknown);
}

JRT_TEST(rtc_stun_binding_roundtrip) {
    std::array<uint8_t, 12> txid{};
    for (size_t i = 0; i < 12; ++i) txid[i] = uint8_t(i + 1);
    const rtc::Bytes req = rtc::stun::binding_request(txid, "relayU:browserU", "relay-password", true);
    const auto r = rtc::stun::parse_binding_request(req.data(), req.size());
    CHECK(r.has_value());
    CHECK_EQ(r->username, std::string("relayU:browserU"));
    CHECK(r->use_candidate && r->has_integrity);
    CHECK(rtc::stun::integrity_ok(req.data(), req.size(), *r, "relay-password"));
    CHECK(!rtc::stun::integrity_ok(req.data(), req.size(), *r, "another-password"));
    rtc::Bytes tampered = req;
    tampered[24] ^= 1;  // inside USERNAME
    const auto t = rtc::stun::parse_binding_request(tampered.data(), tampered.size());
    CHECK(t && !rtc::stun::integrity_ok(tampered.data(), tampered.size(), *t, "relay-password"));
    // Not a binding request / wrong length / wrong cookie
    rtc::Bytes bad = req;
    bad[1] = 0x11;
    CHECK(!rtc::stun::parse_binding_request(bad.data(), bad.size()));
    CHECK(!rtc::stun::parse_binding_request(req.data(), req.size() - 4));
    bad = req;
    bad[4] ^= 0xff;
    CHECK(!rtc::stun::parse_binding_request(bad.data(), bad.size()));

    sockaddr_in from{};
    from.sin_family = AF_INET;
    from.sin_port = htons(54321);
    inet_pton(AF_INET, "192.0.2.7", &from.sin_addr);
    const rtc::Bytes resp = rtc::stun::binding_response(*r, reinterpret_cast<const sockaddr*>(&from), "relay-password");
    CHECK_EQ(get_u16(resp.data()), uint16_t(0x0101));
    CHECK_EQ(size_t(get_u16(resp.data() + 2)) + 20, resp.size());
    CHECK(std::memcmp(resp.data() + 8, txid.data(), 12) == 0);
    // XOR-MAPPED-ADDRESS is the first attribute: family 1, port and address XOR the magic cookie
    CHECK_EQ(get_u16(resp.data() + 20), uint16_t(0x0020));
    CHECK_EQ(uint16_t(get_u16(resp.data() + 26) ^ 0x2112), uint16_t(54321));
    CHECK_EQ(get_u32(resp.data() + 28) ^ 0x2112A442u, 0xC0000207u);
    // The last attribute is FINGERPRINT: CRC-32 of everything before it, XOR 0x5354554e
    const size_t fp = resp.size() - 8;
    CHECK_EQ(get_u16(resp.data() + fp), uint16_t(0x8028));
    // MESSAGE-INTEGRITY sits before it, keyed with the same password
    const size_t mi = fp - 24;
    CHECK_EQ(get_u16(resp.data() + mi), uint16_t(0x0008));
    rtc::Bytes m(resp.begin(), resp.begin() + long(mi));
    put_u16(&m[2], uint16_t(mi - 20 + 24));
    const std::string pw = "relay-password";
    const auto mac = rtc::hmac_sha1({reinterpret_cast<const uint8_t*>(pw.data()), pw.size()}, m);
    CHECK(std::memcmp(mac.data(), resp.data() + mi + 4, 20) == 0);
}

JRT_TEST(rtc_sdp_offer_and_answer) {
    auto o = rtc::sdp::parse_offer(kOffer);
    CHECK(o.has_value());
    CHECK_EQ(o->pt, 106);  // constrained baseline, packetization-mode=1 (not 104: mode 0)
    CHECK_EQ(o->ufrag, std::string("AbCd"));
    CHECK_EQ(o->pwd, std::string("0123456789abcdefghijklmn"));
    CHECK(o->fingerprint.rfind("AA:BB:CC", 0) == 0);
    CHECK_EQ(o->playout_delay_id, 5);
    CHECK(o->nack && o->pli);
    CHECK_EQ(o->sections.size(), size_t(2));
    CHECK_EQ(rtc::sdp::parse_offer(kOffer, 100)->pt, 108);  // a High-profile stream gets the High payload type
    CHECK_EQ(rtc::sdp::parse_offer(kOffer, 77)->pt, 106);   // Main was not offered: fall back

    rtc::sdp::Local l{"relayU", "relayPassword0123456789", "11:22", "192.0.2.1", 8189, 0x01020304};
    const std::string a = rtc::sdp::answer(*o, l);
    CHECK(a.find("a=ice-lite\r\n") != std::string::npos);
    CHECK(a.find("a=group:BUNDLE 0\r\n") != std::string::npos);
    CHECK(a.find("m=video 9 UDP/TLS/RTP/SAVPF 106\r\n") != std::string::npos);
    CHECK(a.find("a=setup:passive\r\n") != std::string::npos);
    CHECK(a.find("a=sendonly\r\n") != std::string::npos);
    CHECK(a.find("a=fmtp:106 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n") != std::string::npos);
    CHECK(a.find("a=extmap:5 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n") != std::string::npos);
    CHECK(a.find("a=candidate:1 1 udp 2130706431 192.0.2.1 8189 typ host\r\n") != std::string::npos);
    CHECK(a.find("a=fingerprint:sha-256 11:22\r\n") != std::string::npos);
    CHECK(a.find("m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n") != std::string::npos);  // refused, but answered
    CHECK(a.find("rtx") == std::string::npos);
    // The answer's m-lines are in the offer's order
    CHECK(a.find("m=video") < a.find("m=audio"));

    CHECK(!rtc::sdp::parse_offer("v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:0\r\n"));
    std::string vp8only = kOffer;
    for (size_t p; (p = vp8only.find("H264/90000")) != std::string::npos;) vp8only.replace(p, 4, "H265");
    CHECK(!rtc::sdp::parse_offer(vp8only));
    std::string nofp = kOffer;
    nofp.erase(nofp.find("a=fingerprint"), 9);
    CHECK(!rtc::sdp::parse_offer(nofp));
}

// Packetize an access unit, depacketize it with the receiver from rtp.hpp, compare.
JRT_TEST(rtc_packetizer_roundtrip) {
    rtc::Bytes au;
    auto add = [&](uint8_t header, size_t n) {
        const uint8_t sc[4] = {0, 0, 0, 1};
        au.insert(au.end(), sc, sc + 4);
        au.push_back(header);
        for (size_t i = 1; i < n; ++i) au.push_back(uint8_t(1 + (i * 7 + header) % 250));
    };
    add(0x09, 2);     // AUD: dropped
    add(0x67, 24);    // SPS
    add(0x68, 6);     // PPS
    add(0x65, 5000);  // IDR, fragmented
    rtc::Packetizer pk(0xCAFEBABE, 106, 5, 1160);
    const auto pkts = pk.packetize(au.data(), au.size(), 123456);
    CHECK_EQ(pkts.size(), size_t(2 + 5));  // SPS, PPS, 5 FU-A fragments of <= 1158 payload bytes
    std::vector<rtc::Bytes> got;
    std::vector<h264::AuInfo> info;
    bool corrupt = false;
    rtp::H264Depacketizer d([&](std::vector<uint8_t>&& a, const h264::AuInfo& i, uint32_t ts, bool c) {
        got.push_back(std::move(a));
        info.push_back(i);
        corrupt |= c;
        CHECK_EQ(ts, 123456u);
    });
    for (size_t i = 0; i < pkts.size(); ++i) {
        const auto& p = pkts[i];
        CHECK(p.data.size() <= 12 + 8 + 1160);
        CHECK_EQ(int(p.data[0]), 0x90);                          // version 2, extension present
        CHECK_EQ(int(p.data[1] & 0x7f), 106);
        CHECK_EQ(bool(p.data[1] & 0x80), i + 1 == pkts.size());  // marker on the last packet only
        CHECK_EQ(get_u16(&p.data[12]), uint16_t(0xBEDE));
        CHECK_EQ(int(p.data[16]), (5 << 4) | 2);                 // id 5, three bytes: min = max = 0
        CHECK_EQ(get_u16(&p.data[2]), uint16_t(1 + i));
        rtp::Packet rp;
        CHECK(rtp::parse(p.data.data(), p.data.size(), rp));
        CHECK_EQ(rp.ssrc, 0xCAFEBABEu);
        d.push(rp);
    }
    CHECK_EQ(got.size(), size_t(1));
    CHECK(!corrupt);
    if (got.size() == 1) {
        CHECK(info[0].idr && info[0].sps && info[0].pps);
        const rtc::Bytes expect(au.begin() + 6, au.end());  // the same AU without its AUD
        CHECK(got[0] == expect);
    }
    CHECK_EQ(pk.packets(), 7u);
    // Without the extension the header is the plain 12 bytes
    rtc::Packetizer plain(1, 96, 0);
    const auto one = plain.packetize(au.data(), au.size(), 1);
    CHECK_EQ(int(one[0].data[0]), 0x80);
    CHECK_EQ(one[0].data.size(), size_t(12 + 24));
}

JRT_TEST(rtc_rtcp_feedback_and_sender_report) {
    // RR with one block, then a generic NACK (PID 1000, BLP 0b101), then a PLI: as Chrome compounds them.
    rtc::Bytes m = unhex("81C90007" "00000001" "CAFEBABE" "20" "FFFFFE" "00001234" "0000005A" "00000000" "00000000");
    const rtc::Bytes nack = unhex("81CD0003" "00000001" "CAFEBABE" "03E80005");
    const rtc::Bytes pli = unhex("81CE0002" "00000001" "CAFEBABE");
    m.insert(m.end(), nack.begin(), nack.end());
    m.insert(m.end(), pli.begin(), pli.end());
    const auto f = rtc::rtcp::parse(m.data(), m.size());
    CHECK(f.has_rr);
    CHECK_EQ(int(f.fraction_lost), 0x20);
    CHECK_EQ(f.lost_total, -2);  // 24-bit signed
    CHECK_EQ(f.jitter, 90u);
    CHECK_EQ(f.nacks.size(), size_t(3));
    if (f.nacks.size() == 3) {
        CHECK_EQ(f.nacks[0], uint16_t(1000));
        CHECK_EQ(f.nacks[1], uint16_t(1001));
        CHECK_EQ(f.nacks[2], uint16_t(1003));
    }
    CHECK(f.keyframe);
    CHECK(!rtc::rtcp::parse(m.data(), 3).has_rr);
    const rtc::Bytes trunc(m.begin(), m.begin() + 40);  // cut inside the NACK: the RR still counts
    CHECK(rtc::rtcp::parse(trunc.data(), trunc.size()).nacks.empty());

    const rtc::Bytes sr = rtc::rtcp::sender_report(0xCAFEBABE, rtc::rtcp::ntp_from_unix_ms(1'000'500), 9000, 7, 4242, "jrt");
    CHECK_EQ(sr.size() % 4, size_t(0));
    CHECK_EQ(int(sr[1]), 200);
    CHECK_EQ(get_u32(&sr[8]), uint32_t(1000 + 2208988800u));  // NTP seconds since 1900
    CHECK_EQ(get_u32(&sr[12]), 0x80000000u);                   // .5 s
    CHECK_EQ(get_u32(&sr[16]), 9000u);
    CHECK_EQ(int(sr[29]), 202);                                // SDES follows
    CHECK(std::memcmp(&sr[38], "jrt", 3) == 0);
}

JRT_TEST(rtc_srtp_key_derivation_rfc3711_b3) {
    if (!rtc::crypto_available()) return;
    const rtc::Bytes key = unhex("E1F97A0D3E018BE0D64FA32C06DE4139"), salt = unhex("0EC675AD498AFEEBB6960B3AABE6");
    rtc::Srtp s(key, salt);
    CHECK_EQ(hex(s.keys().rtp_key), std::string("C61E7A93744F39EE10734AFE3FF7A087"));
    CHECK_EQ(hex(s.keys().rtp_salt), std::string("30CBBC08863D8C85D49DB34A9AE1"));
    CHECK_EQ(hex(s.keys().rtp_auth), std::string("CEBE321F6FF7716B6FD4AB49AF256A156D38BAA4"));
}

JRT_TEST(rtc_srtp_protect_and_srtcp_roundtrip) {
    if (!rtc::crypto_available()) return;
    const rtc::Bytes key = unhex("E1F97A0D3E018BE0D64FA32C06DE4139"), salt = unhex("0EC675AD498AFEEBB6960B3AABE6");
    rtc::Srtp tx(key, salt), rx(key, salt);
    rtc::Bytes pkt = unhex("9060" "FFFE" "00000001" "CAFEBABE" "BEDE0001" "52000000");
    for (int i = 0; i < 40; ++i) pkt.push_back(uint8_t(i));
    const rtc::Bytes plain = pkt;
    CHECK(tx.protect_rtp(pkt));
    CHECK_EQ(pkt.size(), plain.size() + 10);
    CHECK(std::memcmp(pkt.data(), plain.data(), 20) == 0);         // header and extension stay in the clear
    CHECK(std::memcmp(pkt.data() + 20, plain.data() + 20, 40) != 0);  // the payload does not
    // Optional cross-check by another implementation (scripts/webrtc_check.sh reads this with openssl + hashlib).
    if (const char* path = std::getenv("JRT_SRTP_DUMP")) {
        if (FILE* f = std::fopen(path, "w")) {
            std::fprintf(f, "%s %s %s %s\n", hex(key).c_str(), hex(salt).c_str(), hex(plain).c_str(), hex(pkt).c_str());
            std::fclose(f);
        }
    }
    // The sequence number wrapping bumps the rollover counter: same header, different keystream and tag.
    rtc::Bytes a = plain, b = plain;
    put_u16(&a[2], 0xFFFF);
    put_u16(&b[2], 0x0000);
    rtc::Srtp w(key, salt), fresh(key, salt);
    rtc::Bytes b_fresh = b;
    CHECK(w.protect_rtp(a) && w.protect_rtp(b) && fresh.protect_rtp(b_fresh));
    CHECK(b != b_fresh);

    rtc::Bytes rtcp = rtc::rtcp::sender_report(0xCAFEBABE, 1, 2, 3, 4, "jrt");
    const rtc::Bytes clear = rtcp;
    CHECK(tx.protect_rtcp(rtcp));
    CHECK_EQ(rtcp.size(), clear.size() + 14);
    CHECK(std::memcmp(rtcp.data(), clear.data(), 8) == 0);
    rtc::Bytes again = rtcp, bad = rtcp;
    CHECK(rx.unprotect_rtcp(rtcp));
    CHECK(rtcp == clear);
    CHECK(!rx.unprotect_rtcp(again));  // replay
    bad[10] ^= 1;
    rtc::Srtp rx2(key, salt);
    CHECK(!rx2.unprotect_rtcp(bad));   // forged
    rtc::Bytes shorty(12);
    CHECK(!rx2.unprotect_rtcp(shorty));
}

// Two sessions talk to each other in memory, the first client flight lost once.
JRT_TEST(rtc_dtls_handshake_exports_matching_srtp_keys) {
    if (!rtc::crypto_available()) return;
    std::string err;
    auto relay = rtc::DtlsContext::create(err), browser = rtc::DtlsContext::create(err);
    CHECK(relay && browser);
    if (!relay || !browser) return;
    CHECK_EQ(relay->fingerprint().size(), size_t(32 * 3 - 1));
    CHECK(relay->fingerprint() != browser->fingerprint());
    rtc::DtlsSession server(*relay), client(*browser, true);
    std::vector<rtc::Bytes> to_server, to_client;
    client.start(to_server);
    CHECK(!to_server.empty());
    to_server.clear();  // lost
    for (int i = 0; i < 300 && to_server.empty(); ++i) {  // the client's retransmission timer (1 s) fires
        timespec ts{0, 10'000'000};
        nanosleep(&ts, nullptr);
        client.on_timer(to_server);
    }
    CHECK(!to_server.empty());
    for (int round = 0; round < 20; ++round) {
        for (const auto& d : to_server) {
            CHECK(d.size() <= 1300);  // one record flight per datagram, under the MTU
            server.feed(d.data(), d.size(), to_client);
        }
        to_server.clear();
        for (const auto& d : to_client) client.feed(d.data(), d.size(), to_server);
        to_client.clear();
        if (to_server.empty() && server.state() != rtc::DtlsSession::State::Handshaking &&
            client.state() != rtc::DtlsSession::State::Handshaking)
            break;
    }
    CHECK(server.state() == rtc::DtlsSession::State::Ready);
    CHECK(client.state() == rtc::DtlsSession::State::Ready);
    CHECK_EQ(server.peer_fingerprint(), browser->fingerprint());
    CHECK_EQ(client.peer_fingerprint(), relay->fingerprint());
    std::array<uint8_t, 30> sc{}, ss{}, cc{}, cs{};
    CHECK(server.export_keys(sc, ss) && client.export_keys(cc, cs));
    CHECK(sc == cc && ss == cs && sc != ss);
    // What the relay protects with the server key, the browser's side opens with the same key.
    rtc::Srtp tx(std::span<const uint8_t>(ss.data(), 16), std::span<const uint8_t>(ss.data() + 16, 14));
    rtc::Srtp rx(std::span<const uint8_t>(cs.data(), 16), std::span<const uint8_t>(cs.data() + 16, 14));
    rtc::Bytes sr = rtc::rtcp::sender_report(1, 2, 3, 4, 5, "jrt");
    const rtc::Bytes clear = sr;
    CHECK(tx.protect_rtcp(sr) && rx.unprotect_rtcp(sr));
    CHECK(sr == clear);
}

// ------------------------------------------------------------------------------------------------
// The whole path without a browser: a Hub on a real UDP socket, and on the other side the pieces a
// browser has (ICE check, DTLS client, SRTP receiver, NACK/PLI sender), built from the same library.
namespace {

struct Viewer {
    int fd = -1;
    std::unique_ptr<rtc::DtlsContext> ctx;
    std::unique_ptr<rtc::DtlsSession> dtls;
    std::unique_ptr<rtc::Srtp> rx, tx;
    std::string id, ufrag, pwd;
    uint32_t ssrc = 0;
    std::map<uint16_t, rtc::Bytes> got;  // clear RTP by sequence number
    int stun_ok = 0, sender_reports = 0, bad = 0;

    ~Viewer() {
        if (fd >= 0) close(fd);
    }
    static std::string attr(const std::string& sdp, const std::string& key) {
        const size_t a = sdp.find("a=" + key + ":");
        if (a == std::string::npos) return "";
        const size_t b = a + key.size() + 3;
        return sdp.substr(b, sdp.find('\r', b) - b);
    }
    // POST the offer (as the relay's WHEP handler does) and connect a socket to the answer's candidate.
    bool join(rtc::Hub& hub, const std::string& stream, bool wrong_fingerprint = false) {
        std::string err;
        ctx = rtc::DtlsContext::create(err);
        auto other = rtc::DtlsContext::create(err);
        if (!ctx || !other) return false;
        std::string offer = kOffer;
        const size_t f = offer.find("sha-256 ") + 8;
        offer.replace(f, offer.find('\r', f) - f, wrong_fingerprint ? other->fingerprint() : ctx->fingerprint());
        const auto made = hub.create(stream, offer, "127.0.0.1", 0, 0, err);
        if (!made) return false;
        id = made->id;
        ufrag = attr(made->answer, "ice-ufrag");
        pwd = attr(made->answer, "ice-pwd");
        ssrc = uint32_t(std::strtoul(attr(made->answer, "ssrc").c_str(), nullptr, 10));
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(hub.port());
        inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
        return fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0;
    }
    bool sent = false;
    void put(const rtc::Bytes& b) {
        (void)::send(fd, b.data(), b.size(), 0);
        sent = true;
    }
    // Loopback delivery is not instantaneous: wait until what we sent is readable on the hub's socket.
    void serve(rtc::Hub& hub) {
        if (sent) {
            pollfd h{hub.fd(), POLLIN, 0};
            poll(&h, 1, 200);
        }
        sent = false;
        hub.on_readable(1);
    }
    void check(rtc::Hub& hub, const std::string& password) {
        std::array<uint8_t, 12> txid{};
        txid[0] = uint8_t(stun_ok + 1);
        put(rtc::stun::binding_request(txid, ufrag + ":AbCd", password, true));
        pump(hub);
    }
    // Let the hub read, then take everything it sent us.
    void pump(rtc::Hub& hub, int wait_ms = 20) {
        serve(hub);
        pollfd p{fd, POLLIN, 0};
        uint8_t buf[2048];
        while (poll(&p, 1, wait_ms) > 0) {
            const ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
            if (n <= 0) break;
            wait_ms = 0;
            switch (rtc::classify(buf, size_t(n))) {
                case rtc::Demux::Stun:
                    if (get_u16(buf) == 0x0101) ++stun_ok;
                    break;
                case rtc::Demux::Dtls: {
                    std::vector<rtc::Bytes> out;
                    dtls->feed(buf, size_t(n), out);
                    for (const auto& d : out) put(d);
                    serve(hub);
                    wait_ms = 20;
                    break;
                }
                case rtc::Demux::Rtp: {
                    rtc::Bytes pkt(buf, buf + n);
                    if (!rx) break;
                    if (buf[1] >= 192 && buf[1] <= 223) {
                        if (rx->unprotect_rtcp(pkt) && pkt[1] == 200) ++sender_reports;
                    } else if (rx->unprotect_rtp(pkt)) {
                        got[get_u16(&pkt[2])] = std::move(pkt);
                    } else {
                        ++bad;
                    }
                    break;
                }
                default: ++bad;
            }
        }
    }
    bool handshake(rtc::Hub& hub) {
        dtls = std::make_unique<rtc::DtlsSession>(*ctx, true);
        std::vector<rtc::Bytes> out;
        dtls->start(out);
        for (const auto& d : out) put(d);
        for (int i = 0; i < 50 && dtls->state() == rtc::DtlsSession::State::Handshaking; ++i) pump(hub);
        pump(hub);  // the server's last flight, and its verdict on our certificate
        std::array<uint8_t, 30> c{}, s{};
        if (!dtls->export_keys(c, s)) return false;
        rx = std::make_unique<rtc::Srtp>(std::span<const uint8_t>(s.data(), 16), std::span<const uint8_t>(s.data() + 16, 14));
        tx = std::make_unique<rtc::Srtp>(std::span<const uint8_t>(c.data(), 16), std::span<const uint8_t>(c.data() + 16, 14));
        return true;
    }
    // Compound RTCP as a browser sends it: an empty receiver report, then the feedback.
    void feedback(rtc::Hub& hub, const std::vector<uint16_t>& nack, bool pli) {
        rtc::Bytes m = unhex("80C90001" "00000001");
        auto word = [&](uint32_t v) {
            uint8_t b[4];
            put_u32(b, v);
            m.insert(m.end(), b, b + 4);
        };
        if (!nack.empty()) {
            word(0x81CD0000u | uint32_t(2 + nack.size()));
            word(1);
            word(ssrc);
            for (uint16_t seq : nack) word(uint32_t(seq) << 16);
        }
        if (pli) {
            word(0x81CE0002u);
            word(1);
            word(ssrc);
        }
        if (tx->protect_rtcp(m)) put(m);
        pump(hub);
    }
};

rtc::Bytes fake_au(int i, bool key) {
    rtc::Bytes au;
    auto add = [&](uint8_t header, size_t n) {
        const uint8_t sc[4] = {0, 0, 0, 1};
        au.insert(au.end(), sc, sc + 4);
        au.push_back(header);
        for (size_t k = 1; k < n; ++k) au.push_back(uint8_t(1 + (k * 13 + size_t(i) * 7) % 250));
    };
    if (key) {
        add(0x67, 20);
        add(0x68, 5);
    }
    add(key ? 0x65 : 0x41, key ? 6000 : 2500 + size_t(i) * 10);
    return au;
}

bool open_hub(rtc::Hub& hub, double drop_pct) {
    rtc::Hub::Options o;
    o.udp = {"127.0.0.1", 0};
    o.drop_pct = drop_pct;
    std::string err;
    return hub.open(o, err);
}

}  // namespace

JRT_TEST(rtc_hub_end_to_end_with_loss_repaired_by_nack) {
    if (!rtc::crypto_available()) return;
    rtc::Hub hub;
    CHECK(open_hub(hub, 10.0));  // every tenth packet is never sent the first time
    Viewer v;
    CHECK(v.join(hub, "cam"));
    CHECK_EQ(hub.viewers("cam"), size_t(1));

    v.check(hub, "not the password");
    CHECK_EQ(v.stun_ok, 0);
    CHECK(hub.stats_json().find("\"bad_stun\":1") != std::string::npos);
    v.check(hub, v.pwd);
    CHECK_EQ(v.stun_ok, 1);
    CHECK(v.handshake(hub));
    CHECK(hub.stats_json().find("\"connected\":true") != std::string::npos);

    // 60 frames, an IDR every 10. The viewer joined between IDRs: frames 3..9 must not be sent.
    std::vector<rtc::Bytes> sent;
    rtc::Packetizer mirror(1, 106, 5);  // only to know how many packets to expect
    size_t expect_packets = 0;
    const int64_t wall0 = 1'700'000'000'000;
    for (int i = 3; i < 63; ++i) {
        const bool key = i % 10 == 0;
        const rtc::Bytes au = fake_au(i, key);
        hub.on_video("cam", au.data(), au.size(), key, int64_t(i) * 40'000'000, wall0 + i * 40);
        hub.on_video("other", au.data(), au.size(), key, 0, wall0);  // not ours
        if (i >= 10) {
            sent.push_back(au);
            expect_packets += mirror.packetize(au.data(), au.size(), 0).size();
        }
        v.pump(hub, 0);
        // What a receiver does: ask again for every hole below the newest packet it has.
        std::vector<uint16_t> missing;
        if (!v.got.empty())
            for (uint16_t s = 1; s < v.got.rbegin()->first; ++s)
                if (!v.got.count(s)) missing.push_back(s);
        if (!missing.empty()) v.feedback(hub, missing, false);
    }
    std::vector<uint16_t> tail;  // the newest packets can be lost too
    for (uint16_t s = 1; s <= expect_packets; ++s)
        if (!v.got.count(s)) tail.push_back(s);
    if (!tail.empty()) v.feedback(hub, tail, false);
    v.pump(hub);
    CHECK_EQ(v.bad, 0);
    CHECK_EQ(v.got.size(), expect_packets);

    std::vector<rtc::Bytes> out;
    std::vector<uint32_t> stamps;
    bool corrupt = false;
    rtp::H264Depacketizer d([&](std::vector<uint8_t>&& a, const h264::AuInfo&, uint32_t ts, bool c) {
        out.push_back(std::move(a));
        stamps.push_back(ts);
        corrupt |= c;
    });
    for (const auto& [seq, pkt] : v.got) {
        rtp::Packet rp;
        CHECK(rtp::parse(pkt.data(), pkt.size(), rp));
        CHECK_EQ(rp.ssrc, v.ssrc);
        d.push(rp);
    }
    CHECK(!corrupt);
    CHECK_EQ(out.size(), sent.size());
    bool same = out.size() == sent.size();
    for (size_t i = 0; same && i < out.size(); ++i) same = out[i] == sent[i];
    CHECK(same);
    // RTP time starts at capture wall clock * 90 (mod 2^32) and follows the capture clock at 90 kHz.
    if (stamps.size() > 1) {
        CHECK_EQ(stamps[0], uint32_t(uint64_t(wall0 + 10 * 40) * 90));
        CHECK_EQ(stamps[1] - stamps[0], 3600u);
    }

    hub.timers(2'000'000'000);  // a sender report is due
    v.pump(hub);
    CHECK(v.sender_reports >= 1);
    const std::string st = hub.stats_json();
    CHECK(st.find("\"skipped_frames\":7") != std::string::npos);
    CHECK(st.find("\"impaired\":0,") == std::string::npos);       // the test knob did lose packets
    CHECK(st.find("\"retransmitted\":0,") == std::string::npos);  // and they were sent again
    CHECK(st.find("\"not_in_history\":0") != std::string::npos);

    // PLI: the viewer cannot decode. Nothing more until an IDR, then the stream resumes.
    const size_t before = v.got.size();
    v.feedback(hub, {}, true);
    const rtc::Bytes p = fake_au(70, false), k = fake_au(71, true);
    hub.on_video("cam", p.data(), p.size(), false, 70 * 40'000'000ll, wall0 + 70 * 40);
    v.pump(hub);
    CHECK_EQ(v.got.size(), before);
    hub.on_video("cam", k.data(), k.size(), true, 71 * 40'000'000ll, wall0 + 71 * 40);
    v.pump(hub);
    CHECK(v.got.size() > before);

    // WHEP DELETE, and the idle timeout for viewers that just vanish.
    CHECK(hub.remove(v.id));
    CHECK(!hub.remove(v.id));
    CHECK_EQ(hub.sessions(), size_t(0));
    Viewer silent;
    CHECK(silent.join(hub, "cam"));
    hub.timers(10'000'000'000);
    CHECK_EQ(hub.sessions(), size_t(1));
    hub.timers(30'000'000'000);
    CHECK_EQ(hub.sessions(), size_t(0));
}

// A peer whose DTLS certificate is not the one its offer promised gets no media.
JRT_TEST(rtc_hub_rejects_certificate_not_in_offer) {
    if (!rtc::crypto_available()) return;
    rtc::Hub hub;
    CHECK(open_hub(hub, 0));
    Viewer v;
    CHECK(v.join(hub, "cam", true));
    v.check(hub, v.pwd);
    CHECK_EQ(v.stun_ok, 1);
    v.handshake(hub);
    CHECK_EQ(hub.sessions(), size_t(0));
    const rtc::Bytes k = fake_au(0, true);
    hub.on_video("cam", k.data(), k.size(), true, 0, 1);
    v.pump(hub);
    CHECK(v.got.empty());
}
