// =============================================================================
// jrt/vision/yolo.hpp   letterbox geometry + anchor-free YOLO (v8/v11) decode
// =============================================================================
// Decodes the standard single-tensor head of anchor-free YOLO exports
// (Ultralytics v8/v11 ONNX): (4 + nc) x N, rows = cx, cy, w, h in network
// input pixels followed by nc per-class scores already in [0,1]. Both layouts
// are accepted: channel-major [4+nc][N] (the ONNX default) and row-major
// [N][4+nc] (after a transpose some runtimes insert).
//
// The tensor must be float. Quantized NPU outputs (e.g. int8 per-stride heads)
// are dequantized by the runtime-specific glue first; that glue lives next to
// the runtime, not in this SDK-free library.
//
// Letterbox: the network sees the camera image scaled by `scale` (aspect
// preserved) and centred with padding. unmap() takes boxes back to source
// pixels and clamps them to the image.
// =============================================================================
#pragma once
#include <vector>

#include "jrt/vision/types.hpp"

namespace jrt::vision {

struct Letterbox {
    float scale = 1, pad_x = 0, pad_y = 0;
    int src_w = 0, src_h = 0, net_w = 0, net_h = 0;

    static Letterbox fit(int src_w, int src_h, int net_w, int net_h) {
        Letterbox lb;
        lb.src_w = src_w;
        lb.src_h = src_h;
        lb.net_w = net_w;
        lb.net_h = net_h;
        lb.scale = std::min(float(net_w) / float(src_w), float(net_h) / float(src_h));
        lb.pad_x = 0.5f * (float(net_w) - lb.scale * float(src_w));
        lb.pad_y = 0.5f * (float(net_h) - lb.scale * float(src_h));
        return lb;
    }
    Box unmap(const Box& b) const {
        Box o{(b.x0 - pad_x) / scale, (b.y0 - pad_y) / scale, (b.x1 - pad_x) / scale,
              (b.y1 - pad_y) / scale};
        o.x0 = std::clamp(o.x0, 0.f, float(src_w));
        o.x1 = std::clamp(o.x1, 0.f, float(src_w));
        o.y0 = std::clamp(o.y0, 0.f, float(src_h));
        o.y1 = std::clamp(o.y1, 0.f, float(src_h));
        return o;
    }
};

enum class YoloLayout { ChannelMajor, RowMajor };

struct YoloDecodeParams {
    int num_classes = 80;
    float conf_thresh = 0.25f;
    float iou_thresh = 0.45f;
    int max_det = 100;
    float min_side_px = 2.f;  // drop degenerate boxes (in source pixels, after unmap)
};

// Decode + unmap + NMS. `n` = number of candidate boxes (e.g. 8400 at 640x640).
std::vector<Det> decode_yolo(const float* t, int n, YoloLayout layout, const Letterbox& lb,
                             const YoloDecodeParams& p);

}  // namespace jrt::vision
