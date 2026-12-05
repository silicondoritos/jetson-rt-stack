#include "jrt/stamp.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <vector>

#include "jrt/crc.hpp"

namespace jrt::stamp {
namespace {

struct Run {
    bool dark;
    int start, len;
};

bool cell_dark(const uint8_t* row, int width, double center, double w, int thr) {
    int a = int(std::floor(center - 0.25 * w)), b = int(std::ceil(center + 0.25 * w));
    a = std::clamp(a, 0, width - 1);
    b = std::clamp(b, a + 1, width);
    int sum = 0;
    for (int x = a; x < b; ++x) sum += row[x];
    return sum < thr * (b - a);
}

std::optional<uint32_t> read_bits(const uint8_t* row, int width, double x0, double w, int thr) {
    std::array<uint8_t, kCells> bits{};
    for (int k = 0; k < kCells; ++k) bits[size_t(k)] = cell_dark(row, width, x0 + (k + 0.5) * w, w, thr);
    static constexpr uint8_t start[4] = {1, 0, 1, 0}, stop[4] = {0, 1, 0, 1};
    for (int i = 0; i < 4; ++i)
        if (bits[size_t(i)] != start[i] || bits[size_t(kCells - 4 + i)] != stop[i]) return std::nullopt;
    uint32_t v = 0;
    for (int i = 0; i < 32; ++i) v = (v << 1) | bits[size_t(4 + i)];
    uint8_t crc = 0;
    for (int i = 0; i < 8; ++i) crc = uint8_t((crc << 1) | bits[size_t(36 + i)]);
    const uint8_t be[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
    if (crc8(be, 4) != crc) return std::nullopt;
    return v;
}

}  // namespace

std::array<uint8_t, kCells> pattern(uint32_t value) {
    std::array<uint8_t, kCells> p{};
    p[0] = 1; p[1] = 0; p[2] = 1; p[3] = 0;
    for (int i = 0; i < 32; ++i) p[size_t(4 + i)] = (value >> (31 - i)) & 1u;
    const uint8_t be[4] = {uint8_t(value >> 24), uint8_t(value >> 16), uint8_t(value >> 8), uint8_t(value)};
    const uint8_t crc = crc8(be, 4);
    for (int i = 0; i < 8; ++i) p[size_t(36 + i)] = (crc >> (7 - i)) & 1u;
    p[44] = 0; p[45] = 1; p[46] = 0; p[47] = 1;
    return p;
}

void draw(uint8_t* luma, int stride, int width, int height, int x, int y, int cell, int bar_h,
          uint32_t value) {
    auto fill = [&](int x0, int y0, int w, int h, uint8_t v) {
        const int xa = std::max(0, x0), xb = std::min(width, x0 + w);
        const int ya = std::max(0, y0), yb = std::min(height, y0 + h);
        for (int yy = ya; yy < yb; ++yy)
            for (int xx = xa; xx < xb; ++xx) luma[size_t(yy) * size_t(stride) + size_t(xx)] = v;
    };
    fill(x, y, footprint_w(cell), footprint_h(cell, bar_h), kLight);
    const auto bits = pattern(value);
    for (int k = 0; k < kCells; ++k)
        if (bits[size_t(k)]) fill(x + (kQuiet + k) * cell, y + kQuiet * cell, cell, bar_h, kDark);
}

std::optional<uint32_t> decode_row(const uint8_t* row, int width) {
    if (width < kCells * 2) return std::nullopt;
    int lo = 255, hi = 0;
    for (int x = 0; x < width; ++x) {
        lo = std::min<int>(lo, row[x]);
        hi = std::max<int>(hi, row[x]);
    }
    if (hi - lo < 40) return std::nullopt;
    const int thr = (lo + hi) / 2;

    std::vector<Run> runs;
    runs.reserve(256);
    bool cur = row[0] < thr;
    int start = 0;
    for (int x = 1; x <= width; ++x) {
        const bool d = x < width ? row[x] < thr : !cur;
        if (d != cur) {
            runs.push_back({cur, start, x - start});
            cur = d;
            start = x;
        }
    }

    for (size_t i = 1; i + 3 < runs.size(); ++i) {
        const Run* r = &runs[i];
        if (!(r[0].dark && !r[1].dark && r[2].dark && !r[3].dark)) continue;
        // Cells 0..2 are dark/light/dark runs of exactly one cell. Cell 3 is
        // light but merges with any leading 0 data bits, so it only needs to
        // be at least about one cell long.
        const double w = (r[0].len + r[1].len + r[2].len) / 3.0;
        if (w < 1.5) continue;
        bool even = true;
        for (int k = 0; k < 3; ++k)
            if (r[k].len < 0.5 * w || r[k].len > 1.5 * w) even = false;
        if (r[3].len < 0.5 * w) even = false;
        if (!even || runs[i - 1].dark || runs[i - 1].len < w) continue;  // need a quiet zone

        const double x0 = r[0].start;
        const double expect_end = x0 + kCells * w;
        // Candidate stamp ends: a one-cell dark run (the stop's last cell)
        // followed by quiet zone, near the expected end. Closest first.
        std::vector<std::pair<double, double>> cands;  // (distance, end)
        for (size_t j = i + 4; j < runs.size(); ++j) {
            const Run& q = runs[j];
            const double end = q.start + q.len;
            if (end > expect_end + 4 * w) break;
            if (!q.dark || q.len < 0.5 * w || q.len > 1.5 * w) continue;
            if (std::fabs(end - expect_end) > 4 * w) continue;
            const bool quiet_after = j + 1 >= runs.size() || runs[j + 1].len >= w;
            if (quiet_after) cands.push_back({std::fabs(end - expect_end), end});
        }
        std::sort(cands.begin(), cands.end());
        for (const auto& c : cands) {
            const double w2 = (c.second - x0) / kCells;
            if (auto v = read_bits(row, width, x0, w2, thr)) return v;
        }
    }
    return std::nullopt;
}

std::optional<uint32_t> decode(const uint8_t* luma, int stride, int width, int height, int row_step,
                               int min_votes) {
    std::map<uint32_t, int> votes;
    for (int y = 0; y < height; y += std::max(1, row_step))
        if (auto v = decode_row(luma + size_t(y) * size_t(stride), width)) ++votes[*v];
    int best = 0;
    uint32_t val = 0;
    for (const auto& [v, n] : votes)
        if (n > best) {
            best = n;
            val = v;
        }
    if (best < min_votes) return std::nullopt;
    return val;
}

}  // namespace jrt::stamp
