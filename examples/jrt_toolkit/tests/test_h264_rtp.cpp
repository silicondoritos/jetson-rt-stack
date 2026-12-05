#include <string>
#include <vector>

#include "jrt/bytes.hpp"
#include "jrt/h264.hpp"
#include "jrt/rtp.hpp"
#include "jrt_test.hpp"

using namespace jrt;
using Bytes = std::vector<uint8_t>;

namespace {

// Synthetic NALs: header byte + body. Slice bodies start with 0x80 when
// first_mb_in_slice == 0 (ue(v) codeword '1').
Bytes nal(uint8_t hdr, size_t body, uint8_t first = 0x88) {
    Bytes n{hdr};
    for (size_t i = 0; i < body; ++i) n.push_back(i == 0 ? first : uint8_t(0x11 + i % 200));
    return n;
}
const Bytes kSps = {0x67, 0x64, 0x00, 0x28, 0xAC, 0xD9};
const Bytes kPps = {0x68, 0xEE, 0x3C, 0x80};

void annexb(Bytes& out, const Bytes& n, bool four = true) {
    if (four) out.push_back(0);
    out.insert(out.end(), {0, 0, 1});
    out.insert(out.end(), n.begin(), n.end());
}

Bytes mkrtp(uint16_t seq, uint32_t ts, bool marker, const Bytes& payload) {
    Bytes p(12);
    p[0] = 0x80;
    p[1] = uint8_t((marker ? 0x80 : 0) | 96);
    put_u16(&p[2], seq);
    put_u32(&p[4], ts);
    put_u32(&p[8], 0x1234);
    p.insert(p.end(), payload.begin(), payload.end());
    return p;
}

struct Got {
    std::vector<Bytes> aus;
    std::vector<h264::AuInfo> info;
    std::vector<bool> corrupt;
};

void feed(rtp::H264Depacketizer& d, const Bytes& pkt) {
    rtp::Packet p;
    CHECK(rtp::parse(pkt.data(), pkt.size(), p));
    d.push(p);
}

}  // namespace

JRT_TEST(h264_split_and_classify) {
    Bytes s;
    annexb(s, kSps);
    annexb(s, kPps, false);
    annexb(s, nal(0x65, 50));
    auto nals = h264::split(s.data(), s.size());
    CHECK_EQ(nals.size(), size_t(3));
    CHECK_EQ(nals[0].type, h264::kSps);
    CHECK_EQ(nals[1].type, h264::kPps);
    CHECK_EQ(nals[2].type, h264::kIdr);
    CHECK_EQ(nals[2].len, size_t(51));
    auto info = h264::classify(s.data(), s.size());
    CHECK(info.idr && info.sps && info.pps && info.vcl);
    CHECK_EQ(h264::codec_string(kSps.data(), kSps.size()), std::string("avc1.640028"));
    CHECK_EQ(h264::codec_string_from_au(s.data(), s.size()), std::string("avc1.640028"));
}

JRT_TEST(h264_au_assembler_boundaries_any_chunking) {
    // AU0 = SPS PPS IDR(2 slices) ; AU1 = P ; AU2 = AUD P
    Bytes s;
    annexb(s, kSps);
    annexb(s, kPps);
    annexb(s, nal(0x65, 300, 0x88));  // first slice (first_mb = 0)
    annexb(s, nal(0x65, 300, 0x40));  // second slice of the same picture
    annexb(s, nal(0x41, 120, 0x88));
    annexb(s, Bytes{0x09, 0xF0});
    annexb(s, nal(0x41, 90, 0x88));
    for (size_t chunk : {size_t(1), size_t(3), size_t(7), size_t(64), s.size()}) {
        std::vector<Bytes> aus;
        std::vector<h264::AuInfo> infos;
        h264::AuAssembler as([&](Bytes&& au, const h264::AuInfo& i) {
            aus.push_back(std::move(au));
            infos.push_back(i);
        });
        for (size_t off = 0; off < s.size(); off += chunk)
            as.feed(s.data() + off, std::min(chunk, s.size() - off));
        CHECK_EQ(aus.size(), size_t(2));  // the last AU is still open
        as.flush();
        CHECK_EQ(aus.size(), size_t(3));
        if (aus.size() != 3) continue;
        CHECK(infos[0].idr && infos[0].sps && infos[0].pps);
        CHECK_EQ(infos[0].nals, 4);
        CHECK(!infos[1].idr && infos[1].vcl);
        CHECK_EQ(infos[2].nals, 2);
        // Re-split of the emitted AU gives back byte-identical NALs.
        auto n0 = h264::split(aus[0].data(), aus[0].size());
        CHECK_EQ(n0.size(), size_t(4));
        CHECK_EQ(n0[3].len, size_t(301));
    }
}

JRT_TEST(rtp_parse_header_variants) {
    Bytes pl = {0x41, 0x88, 0x01};
    Bytes p = mkrtp(10, 9000, true, pl);
    rtp::Packet pk;
    CHECK(rtp::parse(p.data(), p.size(), pk));
    CHECK(pk.marker);
    CHECK_EQ(int(pk.pt), 96);
    CHECK_EQ(pk.seq, 10);
    CHECK_EQ(pk.ts, 9000u);
    CHECK_EQ(pk.len, size_t(3));
    // padding (2 bytes) + one CSRC + header extension of 1 word
    Bytes q(12);
    q[0] = 0x80 | 0x20 | 0x10 | 0x01;
    q[1] = 96;
    q.insert(q.end(), {0, 0, 0, 9});              // CSRC
    q.insert(q.end(), {0xBE, 0xDE, 0, 1, 1, 2, 3, 4});  // ext: profile, len=1 word
    q.insert(q.end(), pl.begin(), pl.end());
    q.insert(q.end(), {0, 2});                    // 2 bytes padding
    CHECK(rtp::parse(q.data(), q.size(), pk));
    CHECK_EQ(pk.len, size_t(3));
    CHECK_EQ(pk.payload[0], 0x41);
    Bytes bad = p;
    bad[0] = 0x40;  // version 1
    CHECK(!rtp::parse(bad.data(), bad.size(), pk));
}

JRT_TEST(rtp_depack_stapa_fua_single) {
    Got g;
    rtp::H264Depacketizer d([&](Bytes&& au, const h264::AuInfo& i, uint32_t, bool c) {
        g.aus.push_back(std::move(au));
        g.info.push_back(i);
        g.corrupt.push_back(c);
    });
    // AU0: STAP-A(SPS,PPS) + FU-A IDR in 3 fragments
    Bytes stap = {0x78};
    for (const Bytes* n : {&kSps, &kPps}) {
        stap.push_back(0);
        stap.push_back(uint8_t(n->size()));
        stap.insert(stap.end(), n->begin(), n->end());
    }
    const Bytes idr = nal(0x65, 2999);
    Bytes f1 = {0x7C, 0x85}, f2 = {0x7C, 0x05}, f3 = {0x7C, 0x45};
    f1.insert(f1.end(), idr.begin() + 1, idr.begin() + 1000);
    f2.insert(f2.end(), idr.begin() + 1000, idr.begin() + 2000);
    f3.insert(f3.end(), idr.begin() + 2000, idr.end());
    feed(d, mkrtp(100, 3000, false, stap));
    feed(d, mkrtp(101, 3000, false, f1));
    feed(d, mkrtp(102, 3000, false, f2));
    feed(d, mkrtp(103, 3000, true, f3));
    // AU1: single NAL P-frame
    feed(d, mkrtp(104, 6000, true, nal(0x41, 40)));
    CHECK_EQ(g.aus.size(), size_t(2));
    if (g.aus.size() < 2) return;
    CHECK(!g.corrupt[0] && !g.corrupt[1]);
    CHECK(g.info[0].idr && g.info[0].sps && g.info[0].pps);
    auto nals = h264::split(g.aus[0].data(), g.aus[0].size());
    CHECK_EQ(nals.size(), size_t(3));
    CHECK_EQ(nals[2].len, idr.size());
    CHECK(Bytes(g.aus[0].begin() + long(nals[2].off), g.aus[0].begin() + long(nals[2].off + nals[2].len)) == idr);
    CHECK(!g.info[1].idr && g.info[1].vcl);
    CHECK_EQ(d.stats().lost, 0u);
}

JRT_TEST(rtp_depack_loss_marks_corrupt) {
    Got g;
    rtp::H264Depacketizer d([&](Bytes&& au, const h264::AuInfo& i, uint32_t, bool c) {
        g.aus.push_back(std::move(au));
        g.info.push_back(i);
        g.corrupt.push_back(c);
    });
    const Bytes idr = nal(0x65, 2000);
    Bytes f1 = {0x7C, 0x85}, f3 = {0x7C, 0x45};
    f1.insert(f1.end(), idr.begin() + 1, idr.begin() + 1000);
    f3.insert(f3.end(), idr.begin() + 1000, idr.end());
    feed(d, mkrtp(1, 3000, false, f1));
    feed(d, mkrtp(3, 3000, true, f3));  // seq 2 lost
    feed(d, mkrtp(4, 6000, true, nal(0x41, 30)));
    CHECK_EQ(g.aus.size(), size_t(2));
    if (g.aus.size() < 2) return;
    CHECK(g.corrupt[0]);
    CHECK(!g.corrupt[1]);
    CHECK_EQ(d.stats().lost, 1u);

    // Lost marker packet: timestamp change closes the AU as corrupt.
    g = {};
    feed(d, mkrtp(5, 9000, false, nal(0x41, 30)));
    feed(d, mkrtp(7, 12000, true, nal(0x41, 30)));  // seq 6 (marker of ts 9000) lost
    CHECK_EQ(g.aus.size(), size_t(2));
    if (g.aus.size() == 2) {
        CHECK(g.corrupt[0]);
        CHECK(g.corrupt[1]);  // conservative: the gap may have hit this AU's head
    }
    // Late/duplicate packet is ignored.
    const auto before = d.stats().aus;
    feed(d, mkrtp(7, 12000, true, nal(0x41, 30)));
    CHECK_EQ(d.stats().late, 1u);
    CHECK_EQ(d.stats().aus, before);
}

JRT_TEST(rtp_depack_fu_without_start_is_corrupt) {
    bool corrupt = false;
    int n = 0;
    rtp::H264Depacketizer d([&](Bytes&&, const h264::AuInfo&, uint32_t, bool c) {
        corrupt = c;
        ++n;
    });
    Bytes mid = {0x7C, 0x45, 1, 2, 3};
    feed(d, mkrtp(50, 100, true, mid));
    CHECK_EQ(n, 1);
    CHECK(corrupt);
}

// A source that restarts numbers its packets from somewhere else. It must be picked up within
// two packets, not discarded as "late" for half the sequence space.
JRT_TEST(rtp_depack_source_restart) {
    std::vector<bool> corrupt;
    rtp::H264Depacketizer d([&](Bytes&&, const h264::AuInfo&, uint32_t, bool c) { corrupt.push_back(c); });
    for (uint16_t s = 5000; s < 5005; ++s) feed(d, mkrtp(s, uint32_t(s) * 3000, true, nal(0x41, 20)));
    CHECK_EQ(corrupt.size(), size_t(5));
    // Same SSRC, numbering starts again at 100: one packet is spent recognising it.
    for (uint16_t s = 100; s < 106; ++s) feed(d, mkrtp(s, uint32_t(s) * 3000, true, nal(0x41, 20)));
    CHECK_EQ(d.stats().restarts, 1u);
    CHECK_EQ(d.stats().late, 1u);
    CHECK_EQ(corrupt.size(), size_t(10));   // 5 + (6 - 1 discarded)
    CHECK(corrupt[5]);                       // the AU right after the discarded packet is not trusted
    CHECK(!corrupt[6] && !corrupt[9]);
    // A single reordered packet is still just late, and does not restart anything.
    feed(d, mkrtp(103, 1, true, nal(0x41, 20)));
    feed(d, mkrtp(106, 106 * 3000, true, nal(0x41, 20)));
    CHECK_EQ(d.stats().restarts, 1u);
    CHECK_EQ(d.stats().late, 2u);
    CHECK(!corrupt.back());
    // A new SSRC is a new source at once, with nothing counted as lost. Its first AU is a bare slice,
    // which could be the middle of a frame whose start never arrived, so it is not trusted; the next
    // one is.
    Bytes p = mkrtp(8, 74, true, nal(0x41, 20));
    put_u32(&p[8], 0x9999);
    feed(d, p);
    CHECK_EQ(d.stats().restarts, 2u);
    CHECK(corrupt.back());
    p = mkrtp(9, 77, true, nal(0x41, 20));
    put_u32(&p[8], 0x9999);
    feed(d, p);
    CHECK(!corrupt.back());
    CHECK_EQ(d.stats().lost, 0u);
    // An explicit restart drops an open fragment as corrupt.
    Bytes f1 = {0x7C, 0x85, 1, 2, 3};
    Bytes q = mkrtp(10, 99, false, f1);
    put_u32(&q[8], 0x9999);
    feed(d, q);
    const size_t before = corrupt.size();
    d.restart();
    CHECK_EQ(corrupt.size(), before + 1);
    CHECK(corrupt.back());
}

// Nothing before the first packet shows whether earlier packets were lost. A first AU that starts with
// an SPS (or AUD) is a real start; one that starts with anything else may be missing its beginning.
// Found under load: the STAP-A with SPS/PPS lost, the IDR's first fragment arrives, and the rest of
// the frame looks complete.
JRT_TEST(rtp_depack_first_au_must_start_at_its_beginning) {
    std::vector<Bytes> aus;
    std::vector<bool> corrupt;
    rtp::H264Depacketizer d([&](Bytes&& a, const h264::AuInfo&, uint32_t, bool c) {
        aus.push_back(std::move(a));
        corrupt.push_back(c);
    });
    // SPS + PPS in a STAP-A, then the IDR in two FU-A fragments, marker on the last.
    const Bytes sps = nal(0x67, 10), pps = nal(0x68, 4);
    Bytes stap = {0x78};
    for (const Bytes* n : {&sps, &pps}) {
        stap.push_back(uint8_t(n->size() >> 8));
        stap.push_back(uint8_t(n->size()));
        stap.insert(stap.end(), n->begin(), n->end());
    }
    const Bytes fu1 = {0x7C, 0x85, 1, 2, 3}, fu2 = {0x7C, 0x45, 4, 5, 6};
    // The STAP-A is lost: the IDR alone must not pass as clean.
    feed(d, mkrtp(11, 3000, false, fu1));
    feed(d, mkrtp(12, 3000, true, fu2));
    CHECK_EQ(corrupt.size(), size_t(1));
    CHECK(corrupt.back());
    // The next AU is trusted: there is a sequence number to compare with now.
    feed(d, mkrtp(13, 6000, true, nal(0x41, 20)));
    CHECK(!corrupt.back());

    // Everything arrives: the first AU starts with the STAP-A of SPS/PPS and is clean.
    rtp::H264Depacketizer d2([&](Bytes&& a, const h264::AuInfo&, uint32_t, bool c) {
        aus.push_back(std::move(a));
        corrupt.push_back(c);
    });
    feed(d2, mkrtp(10, 3000, false, stap));
    feed(d2, mkrtp(11, 3000, false, fu1));
    feed(d2, mkrtp(12, 3000, true, fu2));
    CHECK(!corrupt.back());
    // After restart() the same rule applies again.
    d2.restart();
    feed(d2, mkrtp(500, 9000, false, fu1));
    feed(d2, mkrtp(501, 9000, true, fu2));
    CHECK(corrupt.back());
}
