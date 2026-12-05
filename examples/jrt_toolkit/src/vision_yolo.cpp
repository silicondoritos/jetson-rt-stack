#include "jrt/vision/yolo.hpp"

namespace jrt::vision {

std::vector<Det> decode_yolo(const float* t, int n, YoloLayout layout, const Letterbox& lb,
                             const YoloDecodeParams& p) {
    const int ch = 4 + p.num_classes;
    auto at = [&](int c, int i) -> float {
        return layout == YoloLayout::ChannelMajor ? t[size_t(c) * size_t(n) + size_t(i)]
                                                  : t[size_t(i) * size_t(ch) + size_t(c)];
    };
    std::vector<Det> out;
    for (int i = 0; i < n; ++i) {
        int best = 0;
        float score = at(4, i);
        for (int c = 1; c < p.num_classes; ++c) {
            const float s = at(4 + c, i);
            if (s > score) {
                score = s;
                best = c;
            }
        }
        if (!(score >= p.conf_thresh)) continue;  // also rejects NaN
        const Box net = Box::from_cxcywh(at(0, i), at(1, i), at(2, i), at(3, i));
        const Box src = lb.unmap(net);
        if (src.w() < p.min_side_px || src.h() < p.min_side_px) continue;
        out.push_back({src, score, best, -1.f});
    }
    nms(out, p.iou_thresh, p.max_det);
    return out;
}

}  // namespace jrt::vision
