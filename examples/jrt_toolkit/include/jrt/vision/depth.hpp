// =============================================================================
// jrt/vision/depth.hpp   robust per-box object distance from a depth map
// =============================================================================
// object_depth() turns a detection box plus a dense depth map (metres, from a
// stereo camera or any depth source) into one distance: the object is taken to
// be the NEAREST COHERENT depth cluster inside the box, so background pixels
// behind it do not drag the estimate the way a plain box median does.
//
//   B1 near edge   : mean of a low-percentile window of the sorted samples,
//                    with the very nearest fraction dropped (flying pixels at
//                    stereo edges). Never a single sample, never a raw minimum.
//   B2 band        : keep the contiguous run [near, near + thickness], where the
//                    thickness scales with range (stereo error grows with Z) and
//                    is clamped to [floor, ceiling].
//   B3 report      : mean of that run with its far tail trimmed.
//
// Deterministic (no RNG, no clock) and allocation-free given a scratch buffer.
// =============================================================================
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace jrt::vision {

struct DepthParams {
    float near_guard_frac = 0.06f;  // B1: drop this nearest fraction first
    float near_win_frac = 0.18f;    // B1: near-edge window upper percentile
    int near_win_min = 3;           // B1: minimum samples in the window
    float band_frac = 0.10f;        // B2: band thickness as a fraction of range
    float band_floor_m = 0.15f;     // B2: minimum thickness
    float band_ceil_m = 1.50f;      // B2: maximum thickness
    float trim_frac = 0.10f;        // B3: far-tail fraction trimmed
    int min_trim_run = 5;           // B3: shorter runs report one sample
    int grid = 28;                  // samples per box side (subsampling)
};

// d: row-major W x H depth in metres (non-finite or <= 0 = invalid).
// sc: scale from box pixel space to depth-map pixels (depth_w / image_w).
// x0..y1: box in image pixels (callers typically inset ~10% first).
// Returns NAN when fewer than 8 valid samples fall inside the box.
inline float object_depth(const float* d, int W, int H, float sc, float x0, float y0, float x1,
                          float y1, std::vector<float>& scratch, const DepthParams& p = {}) {
    const int px0 = std::clamp(int(x0 * sc), 0, W - 1), px1 = std::clamp(int(x1 * sc), 0, W - 1);
    const int py0 = std::clamp(int(y0 * sc), 0, H - 1), py1 = std::clamp(int(y1 * sc), 0, H - 1);
    if (px1 <= px0 || py1 <= py0) return NAN;
    const int sx = std::max(1, (px1 - px0) / p.grid), sy = std::max(1, (py1 - py0) / p.grid);
    const size_t need = size_t((px1 - px0) / sx + 1) * size_t((py1 - py0) / sy + 1);
    if (scratch.size() < need) scratch.resize(need);
    int n = 0;
    for (int y = py0; y <= py1; y += sy)
        for (int x = px0; x <= px1; x += sx) {
            const float z = d[size_t(y) * size_t(W) + size_t(x)];
            if (std::isfinite(z) && z > 0) scratch[size_t(n++)] = z;
        }
    if (n < 8) return NAN;
    std::sort(scratch.begin(), scratch.begin() + n);

    const int guard = int(p.near_guard_frac * float(n));
    const int win_hi = std::min(n, std::max(guard + p.near_win_min, int(p.near_win_frac * float(n))));
    float near_sum = 0.f;
    for (int i = guard; i < win_hi; ++i) near_sum += scratch[size_t(i)];
    const float dnear = near_sum / float(win_hi - guard);

    const float band = dnear + std::clamp(p.band_frac * dnear, p.band_floor_m, p.band_ceil_m);
    int lo = -1, hi = -1;
    for (int i = 0; i < n; ++i)
        if (scratch[size_t(i)] >= dnear) {
            if (lo < 0) lo = i;
            if (scratch[size_t(i)] <= band) hi = i;
            else break;
        }
    if (lo < 0 || hi < lo) return dnear;

    const int run = hi - lo + 1;
    if (run < p.min_trim_run) return scratch[size_t((lo + hi) / 2)];
    const int end = std::max(lo, hi - int(p.trim_frac * float(run)));
    float sum = 0.f;
    for (int i = lo; i <= end; ++i) sum += scratch[size_t(i)];
    return sum / float(end - lo + 1);
}

}  // namespace jrt::vision
