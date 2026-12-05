// fMP4/CMAF writer and the SPS parser behind it. The SPS vectors are real
// libx264 output (ffmpeg testsrc, yuv420p) for three profiles; 1080p also
// exercises frame cropping (1088 coded lines -> 1080).
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "jrt/bytes.hpp"
#include "jrt/fmp4.hpp"
#include "jrt/h264.hpp"
#include "jrt_test.hpp"

using namespace jrt;
using fmp4::fourcc;

namespace {

std::vector<uint8_t> hex(const char* s) {
    std::vector<uint8_t> v;
    for (size_t i = 0; s[i] && s[i + 1]; i += 2) v.push_back(uint8_t(std::stoi(std::string(s + i, 2), nullptr, 16)));
    return v;
}

const char* kSpsHigh360 = "6764001eacb201405ff2e022000003000200000300781e2c5c90";
const char* kPpsHigh360 = "68ebc3cb22c0";
const char* kSpsMain1080 = "674d4028d900780227e5c044000003000400000300f03c60c920";
const char* kSpsBase240 = "6742c00dd90141fb0110000003001000000303c0f142a480";

// Annex-B AU: [AUD] SPS PPS IDR-slice(fake payload)
std::vector<uint8_t> idr_au(const char* sps, const char* pps, size_t slice_bytes) {
    std::vector<uint8_t> au;
    auto add = [&](const std::vector<uint8_t>& nal) {
        const uint8_t sc[4] = {0, 0, 0, 1};
        au.insert(au.end(), sc, sc + 4);
        au.insert(au.end(), nal.begin(), nal.end());
    };
    add({0x09, 0xF0});  // AUD
    add(hex(sps));
    add(hex(pps));
    std::vector<uint8_t> slice(slice_bytes, 0x5A);
    slice[0] = 0x65;  // IDR
    slice[1] = 0x88;  // first_mb_in_slice = 0
    add(slice);
    return au;
}

const fmp4::BoxRef* find(const std::vector<fmp4::BoxRef>& bs, uint32_t t) {
    for (const auto& b : bs)
        if (b.type == t) return &b;
    return nullptr;
}

std::vector<fmp4::BoxRef> children(const std::vector<uint8_t>& buf, const fmp4::BoxRef& b, size_t skip = 0) {
    auto v = fmp4::boxes(buf.data() + b.off + b.header + skip, b.size - b.header - skip);
    for (auto& c : v) c.off += b.off + b.header + skip;
    return v;
}

}  // namespace

JRT_TEST(sps_parses_size_profile_and_rate) {
    struct Case {
        const char* hex;
        int w, h, profile, level;
    } cases[] = {{kSpsHigh360, 640, 360, 100, 30}, {kSpsMain1080, 1920, 1080, 77, 40}, {kSpsBase240, 320, 240, 66, 13}};
    for (const auto& c : cases) {
        const auto sps = hex(c.hex);
        auto s = h264::parse_sps(sps.data(), sps.size());
        CHECK(s.has_value());
        if (!s) continue;
        CHECK_EQ(s->width, c.w);
        CHECK_EQ(s->height, c.h);
        CHECK_EQ(s->profile_idc, c.profile);
        CHECK_EQ(s->level_idc, c.level);
        CHECK(s->num_units_in_tick > 0);
        CHECK_NEAR(double(s->time_scale) / (2.0 * s->num_units_in_tick), 30.0, 1e-9);
    }
}

JRT_TEST(sps_rejects_truncation_and_noise) {
    const auto sps = hex(kSpsHigh360);
    for (size_t n = 0; n < 8; ++n) CHECK(!h264::parse_sps(sps.data(), n));  // cut before the size fields
    std::mt19937 rng(7);
    for (int i = 0; i < 20'000; ++i) {  // must never read out of bounds (ASan) or loop
        std::vector<uint8_t> b(1 + rng() % 40);
        for (auto& x : b) x = uint8_t(rng());
        b[0] = 0x67;
        (void)h264::parse_sps(b.data(), b.size());
    }
}

JRT_TEST(fmp4_config_and_avcc_sample) {
    const auto au = idr_au(kSpsHigh360, kPpsHigh360, 300);
    auto cfg = fmp4::config_from_annexb(au.data(), au.size());
    CHECK(cfg.has_value());
    if (!cfg) return;
    CHECK_EQ(cfg->codec, std::string("avc1.64001E"));
    CHECK_EQ(cfg->width, 640);
    CHECK_EQ(cfg->height, 360);
    const auto s = fmp4::avcc_from_annexb(au.data(), au.size());
    CHECK_EQ(s.size(), size_t(4 + 300));  // AUD, SPS and PPS dropped; one length-prefixed slice
    CHECK_EQ(get_u32(s.data()), 300u);
    CHECK_EQ(int(s[4]), 0x65);
    const uint8_t no_sps[] = {0, 0, 0, 1, 0x41, 0x9A};
    CHECK(!fmp4::config_from_annexb(no_sps, sizeof no_sps));
}

JRT_TEST(fmp4_init_segment_structure) {
    const auto au = idr_au(kSpsMain1080, kPpsHigh360, 50);
    auto cfg = fmp4::config_from_annexb(au.data(), au.size());
    CHECK(cfg.has_value());
    if (!cfg) return;
    const auto init = fmp4::init_segment(*cfg);
    const auto top = fmp4::boxes(init.data(), init.size());
    CHECK_EQ(top.size(), size_t(2));
    CHECK(top.size() == 2 && top[0].type == fourcc("ftyp") && top[1].type == fourcc("moov"));
    CHECK_EQ(top.back().off + top.back().size, init.size());  // sizes add up exactly
    const auto moov = children(init, top[1]);
    CHECK(find(moov, fourcc("mvhd")) && find(moov, fourcc("trak")) && find(moov, fourcc("mvex")));
    // trak/mdia/minf/stbl/stsd/avc1/avcC, each size consistent with its parent
    const auto* trak = find(moov, fourcc("trak"));
    const auto mdia = children(init, *find(children(init, *trak), fourcc("mdia")));
    const auto minf = children(init, *find(mdia, fourcc("minf")));
    const auto stbl = children(init, *find(minf, fourcc("stbl")));
    const auto* stsd = find(stbl, fourcc("stsd"));
    CHECK(stsd != nullptr);
    if (!stsd) return;
    const auto entries = children(init, *stsd, 8);  // full box + entry_count
    CHECK(entries.size() == 1 && entries[0].type == fourcc("avc1"));
    const auto avc1_kids = children(init, entries[0], 78);  // VisualSampleEntry fixed fields
    const auto* avcc = find(avc1_kids, fourcc("avcC"));
    CHECK(avcc != nullptr);
    if (!avcc) return;
    const uint8_t* a = init.data() + avcc->off + 8;
    CHECK_EQ(int(a[0]), 1);
    CHECK_EQ(int(a[1]), 77);  // profile from the SPS
    CHECK_EQ(int(a[4]), 0xFF);  // 4-byte lengths
    const auto sps = hex(kSpsMain1080);
    CHECK_EQ(size_t(get_u16(a + 6)), sps.size());
    CHECK(std::memcmp(a + 8, sps.data(), sps.size()) == 0);
    // width/height in the sample entry
    const uint8_t* e = init.data() + entries[0].off + 8;
    CHECK_EQ(int(get_u16(e + 24)), 1920);
    CHECK_EQ(int(get_u16(e + 26)), 1080);
}

JRT_TEST(fmp4_fragment_offsets_sizes_and_flags) {
    std::vector<fmp4::Sample> s;
    for (int i = 0; i < 3; ++i) {
        auto d = std::make_shared<fmp4::Bytes>(size_t(100 + 50 * i), uint8_t(i + 1));
        s.push_back({d, 3000, i == 0});
    }
    fmp4::FragmentInfo fi;
    fi.sequence = 42;
    fi.base_dts = 0x1'0000'0005ull;  // > 32 bits: tfdt must be version 1
    fi.capture_wall_ms = 1'760'000'000'123;
    const auto f = fmp4::fragment(fi, s);
    const auto top = fmp4::boxes(f.data(), f.size());
    CHECK_EQ(top.size(), size_t(3));
    if (top.size() != 3) return;
    CHECK(top[0].type == fourcc("prft") && top[1].type == fourcc("moof") && top[2].type == fourcc("mdat"));
    CHECK_EQ(top[2].off + top[2].size, f.size());
    // prft round-trips the wall clock to the millisecond
    CHECK_EQ(fmp4::unix_ms_from_ntp(get_u64(f.data() + top[0].off + 16)), fi.capture_wall_ms);
    const auto moof = children(f, top[1]);
    CHECK_EQ(get_u32(f.data() + find(moof, fourcc("mfhd"))->off + 12), 42u);
    const auto traf = children(f, *find(moof, fourcc("traf")));
    const auto* tfdt = find(traf, fourcc("tfdt"));
    CHECK(tfdt && f[tfdt->off + 8] == 1);
    CHECK_EQ(get_u64(f.data() + tfdt->off + 12), fi.base_dts);
    const auto* trun = find(traf, fourcc("trun"));
    CHECK(trun != nullptr);
    if (!trun) return;
    const uint8_t* t = f.data() + trun->off + 12;
    CHECK_EQ(get_u32(t), 3u);
    const uint32_t data_offset = get_u32(t + 4);
    CHECK_EQ(size_t(top[1].off + data_offset), top[2].off + 8);  // first byte of mdat payload
    size_t sum = 0;
    for (int i = 0; i < 3; ++i) {
        const uint8_t* e = t + 8 + 12 * i;
        CHECK_EQ(get_u32(e), 3000u);
        CHECK_EQ(size_t(get_u32(e + 4)), s[size_t(i)].data->size());
        CHECK_EQ(get_u32(e + 8), i == 0 ? 0x02000000u : 0x01010000u);
        sum += get_u32(e + 4);
    }
    CHECK_EQ(top[2].size - 8, sum);
    CHECK_EQ(int(f[top[1].off + data_offset + 150]), 2);  // second sample's bytes where trun says
}

JRT_TEST(fmp4_box_reader_survives_garbage) {
    std::mt19937 rng(3);
    for (int i = 0; i < 20'000; ++i) {
        std::vector<uint8_t> b(rng() % 64);
        for (auto& x : b) x = uint8_t(rng());
        for (const auto& bx : fmp4::boxes(b.data(), b.size())) CHECK(bx.off + bx.size <= b.size());
    }
}

JRT_TEST(ntp_conversion_round_trips) {
    for (int64_t ms : {int64_t(0), int64_t(1), int64_t(999), int64_t(1'700'000'000'000), int64_t(4'000'000'000'999)})
        CHECK_EQ(fmp4::unix_ms_from_ntp(fmp4::ntp_from_unix_ms(ms)), ms);
}
