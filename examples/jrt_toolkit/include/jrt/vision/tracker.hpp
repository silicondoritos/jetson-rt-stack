// =============================================================================
// jrt/vision/tracker.hpp   multi-object tracker (Kalman CV + Hungarian IoU)
// =============================================================================
// SORT-style tracking-by-detection, runtime-agnostic:
//
//   predict  each track's centre and size with independent constant-velocity
//            Kalman filters (state = value + rate, white-noise acceleration),
//            noise scaled to the box height so near/far objects behave alike;
//   associate predicted boxes to detections with the Hungarian algorithm on
//            cost = 1 - IoU, gated at iou_gate, class-aware by default;
//   update   matched tracks; unmatched detections start tentative tracks;
//            unmatched tracks coast on their prediction for up to max_misses
//            frames before deletion.
//
// A track gets a public id only when it is confirmed (min_hits consecutive
// matches), so ids stay dense and one-frame false positives never surface.
// dt-aware: pass the real inter-frame interval and velocities come out in
// pixels per second, robust to dropped or irregular frames.
// =============================================================================
#pragma once
#include <vector>

#include "jrt/vision/one_euro.hpp"
#include "jrt/vision/types.hpp"

namespace jrt::vision {

struct Kalman1D {
    float x = 0, v = 0, p00 = 0, p01 = 0, p11 = 0;
    void init(float x0, float var_x, float var_v) {
        x = x0;
        v = 0;
        p00 = var_x;
        p01 = 0;
        p11 = var_v;
    }
    void predict(float dt, float q) {  // q = acceleration variance
        x += v * dt;
        const float dt2 = dt * dt;
        p00 += 2.f * dt * p01 + dt2 * p11 + q * dt2 * dt2 * 0.25f;
        p01 += dt * p11 + q * dt2 * dt * 0.5f;
        p11 += q * dt2;
    }
    void update(float z, float r) {
        const float s = p00 + r;
        const float k0 = p00 / s, k1 = p01 / s;
        const float y = z - x;
        x += k0 * y;
        v += k1 * y;
        const float n00 = (1.f - k0) * p00, n01 = (1.f - k0) * p01, n11 = p11 - k1 * p01;
        p00 = n00;
        p01 = n01;
        p11 = n11;
    }
};

struct TrackerParams {
    float iou_gate = 0.2f;     // minimum IoU(prediction, detection) to associate
    int min_hits = 3;          // consecutive matches before a track is reported
    int max_misses = 15;       // frames a confirmed track may coast unmatched
    bool class_aware = true;   // never associate across classes
    float accel_frac = 3.0f;   // accel std-dev as box heights / s^2
    float meas_frac = 0.05f;   // measurement std-dev as a fraction of box height
    float dist_min_cutoff = 0.5f, dist_beta = 0.05f;  // 1-Euro on range
};

struct Track {
    int id = -1;  // public id; -1 while tentative
    int cls = 0;
    float score = 0;
    Box box;           // filtered box (prediction while coasting)
    float vx = 0, vy = 0;  // centre velocity, pixels / s
    float dist_m = -1;     // smoothed range, <0 unknown
    int hits = 0, misses = 0, age = 0;
    bool confirmed = false;
    // filter state
    Kalman1D kx, ky, kw, kh;
    OneEuro dist_f;
};

class Tracker {
   public:
    explicit Tracker(TrackerParams p = {}) : p_(p) {}
    // Advance dt seconds and associate this frame's detections. Returns the
    // confirmed tracks (coasting ones included, misses > 0).
    std::vector<Track> update(const std::vector<Det>& dets, float dt);
    const std::vector<Track>& all() const { return tracks_; }
    void reset() {
        tracks_.clear();
        next_id_ = 1;
    }

   private:
    void start(const Det& d);
    TrackerParams p_;
    std::vector<Track> tracks_;
    int next_id_ = 1;
};

}  // namespace jrt::vision
