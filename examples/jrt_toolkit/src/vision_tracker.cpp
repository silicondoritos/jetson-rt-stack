#include "jrt/vision/tracker.hpp"

#include <algorithm>

#include "jrt/vision/hungarian.hpp"

namespace jrt::vision {
namespace {

Box state_box(const Track& t) {
    return Box::from_cxcywh(t.kx.x, t.ky.x, std::max(1.f, t.kw.x), std::max(1.f, t.kh.x));
}

}  // namespace

void Tracker::start(const Det& d) {
    Track t;
    t.cls = d.cls;
    t.score = d.score;
    const float h = std::max(1.f, d.box.h());
    const float r = (p_.meas_frac * h) * (p_.meas_frac * h);
    const float vv = (2.f * h) * (2.f * h);  // unknown velocity: ~2 box heights / s
    t.kx.init(d.box.cx(), r, vv);
    t.ky.init(d.box.cy(), r, vv);
    t.kw.init(d.box.w(), r, vv);
    t.kh.init(d.box.h(), r, vv);
    t.dist_f.min_cutoff = p_.dist_min_cutoff;
    t.dist_f.beta = p_.dist_beta;
    if (d.dist_m >= 0) t.dist_m = t.dist_f.filter(d.dist_m, 0.033f);
    t.hits = 1;
    t.box = d.box;
    if (p_.min_hits <= 1) {
        t.confirmed = true;
        t.id = next_id_++;
    }
    tracks_.push_back(t);
}

std::vector<Track> Tracker::update(const std::vector<Det>& dets, float dt) {
    if (!(dt > 0.f)) dt = 1.f / 30.f;

    // 1. predict
    for (Track& t : tracks_) {
        const float h = std::max(1.f, t.kh.x);
        const float q = (p_.accel_frac * h) * (p_.accel_frac * h);
        t.kx.predict(dt, q);
        t.ky.predict(dt, q);
        t.kw.predict(dt, q * 0.25f);
        t.kh.predict(dt, q * 0.25f);
        t.box = state_box(t);
        ++t.age;
    }

    // 2. associate (Hungarian on 1 - IoU, gated)
    const int nt = int(tracks_.size()), nd = int(dets.size());
    std::vector<int> det_of(size_t(nt), -1);
    std::vector<char> det_used(size_t(nd), 0);
    if (nt > 0 && nd > 0) {
        std::vector<float> cost(size_t(nt) * size_t(nd), 1.f);
        for (int i = 0; i < nt; ++i)
            for (int j = 0; j < nd; ++j) {
                if (p_.class_aware && tracks_[size_t(i)].cls != dets[size_t(j)].cls) continue;
                cost[size_t(i) * size_t(nd) + size_t(j)] = 1.f - iou(tracks_[size_t(i)].box, dets[size_t(j)].box);
            }
        const std::vector<int> a = hungarian(cost, nt, nd);
        for (int i = 0; i < nt; ++i) {
            const int j = a[size_t(i)];
            if (j < 0) continue;
            if (1.f - cost[size_t(i) * size_t(nd) + size_t(j)] < p_.iou_gate) continue;
            det_of[size_t(i)] = j;
            det_used[size_t(j)] = 1;
        }
    }

    // 3. update matched, age unmatched
    for (int i = 0; i < nt; ++i) {
        Track& t = tracks_[size_t(i)];
        const int j = det_of[size_t(i)];
        if (j < 0) {
            ++t.misses;
            continue;
        }
        const Det& d = dets[size_t(j)];
        const float h = std::max(1.f, d.box.h());
        const float r = (p_.meas_frac * h) * (p_.meas_frac * h);
        t.kx.update(d.box.cx(), r);
        t.ky.update(d.box.cy(), r);
        t.kw.update(d.box.w(), r);
        t.kh.update(d.box.h(), r);
        t.box = state_box(t);
        t.score = d.score;
        if (d.dist_m >= 0) t.dist_m = t.dist_f.filter(d.dist_m, dt);
        ++t.hits;
        t.misses = 0;
        if (!t.confirmed && t.hits >= p_.min_hits) {
            t.confirmed = true;
            t.id = next_id_++;
        }
    }
    for (Track& t : tracks_) {
        t.vx = t.kx.v;
        t.vy = t.ky.v;
    }

    // 4. prune: tentative tracks die on their first miss, confirmed after max_misses
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(),
                                 [&](const Track& t) {
                                     return t.misses > (t.confirmed ? p_.max_misses : 0);
                                 }),
                  tracks_.end());

    // 5. birth
    for (int j = 0; j < nd; ++j)
        if (!det_used[size_t(j)]) start(dets[size_t(j)]);

    std::vector<Track> out;
    for (const Track& t : tracks_)
        if (t.confirmed) out.push_back(t);
    return out;
}

}  // namespace jrt::vision
