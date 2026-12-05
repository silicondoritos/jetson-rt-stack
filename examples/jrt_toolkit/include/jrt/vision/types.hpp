// =============================================================================
// jrt/vision/types.hpp   boxes, detections, IoU, class-aware NMS
// =============================================================================
// Runtime-agnostic: a detection is just corners + score + class, in whatever
// pixel space the caller works in. Nothing here knows about TensorRT, ONNX
// Runtime or the Metis runtime; decoders (yolo.hpp) produce these, trackers
// (tracker.hpp) consume them.
// =============================================================================
#pragma once
#include <algorithm>
#include <vector>

namespace jrt::vision {

struct Box {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float w() const { return x1 - x0; }
    float h() const { return y1 - y0; }
    float cx() const { return 0.5f * (x0 + x1); }
    float cy() const { return 0.5f * (y0 + y1); }
    float area() const { return std::max(0.f, w()) * std::max(0.f, h()); }
    static Box from_cxcywh(float cx, float cy, float w, float h) {
        return {cx - 0.5f * w, cy - 0.5f * h, cx + 0.5f * w, cy + 0.5f * h};
    }
};

struct Det {
    Box box;
    float score = 0;
    int cls = 0;
    float dist_m = -1;  // optional range from depth/rangefinder; <0 = unknown
};

inline float iou(const Box& a, const Box& b) {
    const float ix = std::max(0.f, std::min(a.x1, b.x1) - std::max(a.x0, b.x0));
    const float iy = std::max(0.f, std::min(a.y1, b.y1) - std::max(a.y0, b.y0));
    const float inter = ix * iy;
    const float uni = a.area() + b.area() - inter;
    return uni > 0 ? inter / uni : 0.f;
}

// Greedy per-class NMS, in place: highest score first; a box is suppressed only
// by a kept box of the SAME class (a person in front of a car keeps both).
inline void nms(std::vector<Det>& dets, float iou_thresh, int max_out) {
    std::sort(dets.begin(), dets.end(), [](const Det& a, const Det& b) { return a.score > b.score; });
    std::vector<Det> kept;
    kept.reserve(size_t(std::max(0, max_out)));
    for (const Det& d : dets) {
        bool keep = true;
        for (const Det& k : kept)
            if (k.cls == d.cls && iou(k.box, d.box) > iou_thresh) {
                keep = false;
                break;
            }
        if (keep) {
            kept.push_back(d);
            if (int(kept.size()) >= max_out) break;
        }
    }
    dets.swap(kept);
}

}  // namespace jrt::vision
