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
