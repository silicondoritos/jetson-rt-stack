#include <algorithm>
#include <cmath>
#include <random>
#include <string>
#include <vector>

#include "jrt/stamp.hpp"
#include "jrt_test.hpp"

using namespace jrt;

namespace {

struct Img {
    int w, h;
    std::vector<uint8_t> px;
    Img(int w_, int h_, uint8_t fill = 128) : w(w_), h(h_), px(size_t(w_) * size_t(h_), fill) {}
    uint8_t* row(int y) { return px.data() + size_t(y) * size_t(w); }
};

// Busy background so the decoder has to find the stamp, not just "the only edges".
void busy_background(Img& im, int seed) {
    std::mt19937 rng{uint32_t(seed)};
    std::uniform_int_distribution<int> d(0, 255);
    for (int y = 0; y < im.h; ++y)
        for (int x = 0; x < im.w; ++x) im.row(y)[x] = uint8_t((x * 3 + y * 5 + d(rng) / 4) & 0xFF);
}

void box_blur3(Img& im) {
    Img o = im;
    for (int y = 0; y < im.h; ++y)
        for (int x = 1; x < im.w - 1; ++x)
            o.row(y)[x] = uint8_t((im.row(y)[x - 1] + im.row(y)[x] + im.row(y)[x + 1]) / 3);
    im = o;
}

void noise(Img& im, int amp, int seed) {
    std::mt19937 rng{uint32_t(seed)};
    std::uniform_int_distribution<int> d(-amp, amp);
    for (auto& p : im.px) p = uint8_t(std::clamp(int(p) + d(rng), 0, 255));
}

// Bilinear horizontal+vertical rescale by a non-integer factor.
Img rescale(const Img& in, double f) {
    Img o(int(in.w * f), int(in.h * f));
    for (int y = 0; y < o.h; ++y)
        for (int x = 0; x < o.w; ++x) {
            const double sx = std::min(in.w - 1.001, x / f), sy = std::min(in.h - 1.001, y / f);
            const int x0 = int(sx), y0 = int(sy);
            const double ax = sx - x0, ay = sy - y0;
            auto at = [&](int xx, int yy) { return double(in.px[size_t(yy) * size_t(in.w) + size_t(xx)]); };
            const double v = (1 - ay) * ((1 - ax) * at(x0, y0) + ax * at(x0 + 1, y0)) +
                             ay * ((1 - ax) * at(x0, y0 + 1) + ax * at(x0 + 1, y0 + 1));
            o.row(y)[x] = uint8_t(std::lround(v));
        }
    return o;
}

}  // namespace

JRT_TEST(stamp_pattern_layout) {
    const auto p = stamp::pattern(0x80000001u);
    CHECK(p[0] == 1 && p[1] == 0 && p[2] == 1 && p[3] == 0);
    CHECK(p[4] == 1);   // MSB of value
    CHECK(p[35] == 1);  // LSB of value
    CHECK(p[44] == 0 && p[45] == 1 && p[46] == 0 && p[47] == 1);
}

JRT_TEST(stamp_golden_matches_web_decoder) {
    // Same literal is asserted in web/test/run.mjs: C++ and JS agree on the layout.
    const auto p = stamp::pattern(0xDEADBEEFu);
    std::string s;
    for (uint8_t b : p) s += char('0' + b);
    CHECK_EQ(s, std::string("101011011110101011011011111011101111110010100101"));
}

JRT_TEST(stamp_roundtrip_clean_many_sizes_and_positions) {
    const uint32_t values[] = {0u, 1u, 0xFFFFFFFFu, 0xDEADBEEFu, 1733372400u};
    int ok = 0, total = 0;
    for (int cell : {3, 4, 6, 8, 12})
        for (uint32_t v : values) {
            Img im(1280, 200);
            busy_background(im, cell);
            const int x = 7 * cell + 13;
            stamp::draw(im.px.data(), im.w, im.w, im.h, x, 30, cell, 4 * cell, v);
            auto got = stamp::decode(im.px.data(), im.w, im.w, im.h);
            ++total;
            if (got && *got == v) ++ok;
        }
    CHECK_EQ(ok, total);
}

JRT_TEST(stamp_survives_blur_noise_and_rescale) {
    const uint32_t v = 0x5A5AC3C3u;
    Img im(1280, 160);
    busy_background(im, 3);
    stamp::draw(im.px.data(), im.w, im.w, im.h, 40, 20, 8, 32, v);
    box_blur3(im);
    noise(im, 20, 9);
    for (double f : {1.0, 0.83, 0.71, 1.37}) {
        Img s = rescale(im, f);
        auto got = stamp::decode(s.px.data(), s.w, s.w, s.h);
        CHECK(got.has_value());
        if (got) CHECK_EQ(*got, v);
    }
}

JRT_TEST(stamp_rejects_corruption_and_absence) {
    Img im(1280, 100);
    busy_background(im, 5);
    CHECK(!stamp::decode(im.px.data(), im.w, im.w, im.h).has_value());  // no stamp at all
    const int cell = 8;
    stamp::draw(im.px.data(), im.w, im.w, im.h, 40, 10, cell, 32, 0x12345678u);
    // Flip one data cell across the whole bar: CRC must reject it.
    const int x0 = 40 + (stamp::kQuiet + 10) * cell;
    for (int y = 10 + 2 * cell; y < 10 + 2 * cell + 32; ++y)
        for (int x = x0; x < x0 + cell; ++x) im.row(y)[x] = uint8_t(251 - im.row(y)[x]);
    CHECK(!stamp::decode(im.px.data(), im.w, im.w, im.h).has_value());
}

JRT_TEST(stamp_age_wraps) {
    CHECK_EQ(stamp::age_ms(1000, 900), 100);
    CHECK_EQ(stamp::age_ms(int64_t(1) << 32, 0xFFFFFFF6u), 10);  // across the 2^32 wrap
    CHECK_EQ(stamp::age_ms(900, 1000), -100);
}
