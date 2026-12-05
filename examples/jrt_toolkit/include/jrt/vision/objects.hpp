// =============================================================================
// jrt/vision/objects.hpp   detection-in / objects-out JSON messages
// =============================================================================
// The contract between any detector and the toolkit (docs/JRT_PROTOCOL.md#objects):
//
// detections (detector -> jrt-track), image pixels:
//   {"t_ns":123,"w":1920,"h":1080,
//    "dets":[{"box":[x0,y0,x1,y1],"score":0.91,"cls":0,"dist_m":4.2}]}
//
// objects (jrt-track -> jrt-push -> relay -> viewer), boxes normalized to [0,1]
// so the overlay is independent of the stream resolution:
//   {"t_ns":123,"w":1920,"h":1080,
//    "objects":[{"id":7,"cls":0,"label":"person","score":0.91,
//                "box":[0.10,0.20,0.30,0.60],"vx":0.05,"vy":0.0,
//                "dist_m":4.2,"coast":false}]}
// vx/vy are in image-widths/heights per second. dist_m is omitted if unknown.
// =============================================================================
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jrt/vision/tracker.hpp"

namespace jrt::vision {

struct DetFrame {
    int64_t t_ns = 0;
    int w = 0, h = 0;
    std::vector<Det> dets;
};

std::optional<DetFrame> parse_detections(std::string_view json, size_t max_dets = 512);
std::string detections_json(const DetFrame& f);
std::string objects_json(int64_t t_ns, int w, int h, const std::vector<Track>& tracks,
                         const std::vector<std::string>& labels);

}  // namespace jrt::vision
