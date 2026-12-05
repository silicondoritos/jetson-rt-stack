// =============================================================================
// jrt-track   detector-agnostic tracking service: detections in, objects out
// =============================================================================
// Any detector (the Metis samples in jetson-rt-stack, a TensorRT engine, an
// ONNX Runtime script, jrt-synth) sends one detection JSON datagram per frame
// (docs/JRT_PROTOCOL.md#objects). jrt-track runs the Kalman + Hungarian tracker,
// smooths range with a 1-Euro filter, and emits the tracked objects JSON,
// normalized to the frame, to jrt-push --objects for the viewer overlay.
//
//   detector -> udp:5602 -> jrt-track -> udp:5601 -> jrt-push --objects
// =============================================================================
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/net.hpp"
#include "jrt/stats.hpp"
#include "jrt/vision/objects.hpp"
#include "jrt/vision/tracker.hpp"

using namespace jrt;

namespace {
std::vector<std::string> load_labels(const std::string& path) {
    std::vector<std::string> out;
    if (path.empty()) return out;
    std::ifstream f(path);
    for (std::string line; std::getline(f, line) && out.size() < 4096;) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 48) line.resize(48);
        out.push_back(line);
    }
    return out;
}
std::string strip_udp(const std::string& s) { return s.rfind("udp://", 0) == 0 ? s.substr(6) : s; }
}  // namespace

int main(int argc, char** argv) {
    app::set_tag("track");
    app::Args a(argc, argv);
    const std::string in = a.str("in", "udp://127.0.0.1:5602");
    const std::string outs = a.str("out", "udp://127.0.0.1:5601");
    const std::string labels_path = a.str("labels", "");
    vision::TrackerParams tp;
    tp.iou_gate = float(a.num("iou-gate", tp.iou_gate));
    tp.min_hits = int(a.integer("min-hits", tp.min_hits));
    tp.max_misses = int(a.integer("max-misses", tp.max_misses));
    tp.class_aware = !a.flag("class-agnostic");
    const double min_score = a.num("min-score", 0.3);
    const double stats_every = a.num("stats-every", 5.0);
    if (a.help()) {
        std::puts(
            "jrt-track: detections JSON in, tracked objects JSON out\n\n"
            "  --in udp://ADDR      detection input            (127.0.0.1:5602)\n"
            "  --out udp://ADDR     objects output             (127.0.0.1:5601)\n"
            "  --labels FILE        class names, one per line  (data/coco80.txt)\n"
            "  --min-score X        ignore weaker detections   (0.3)\n"
            "  --iou-gate X         association gate           (0.2)\n"
            "  --min-hits N         frames to confirm a track  (3)\n"
            "  --max-misses N       frames a track may coast   (15)\n"
            "  --class-agnostic     associate across classes\n"
            "  --cpu N --rt PRIO    pin + SCHED_FIFO\n");
        return 0;
    }
    app::apply_rt(a);
    if (auto u = a.unknown(); !u.empty()) {
        std::fprintf(stderr, "unknown option %s (see --help)\n", u.front().c_str());
        return 2;
    }
    app::install_signal_handlers();
    const auto in_hp = net::parse_hostport(strip_udp(in), 5602);
    const auto out_hp = net::parse_hostport(strip_udp(outs), 5601);
    std::string err;
    int in_fd = -1, out_fd = -1;
    if (!in_hp || (in_fd = net::bind_udp(*in_hp, 1 << 20, err)) < 0 || !out_hp ||
        (out_fd = net::udp_connect(*out_hp, err)) < 0) {
        app::log("socket setup: %s", err.empty() ? "bad address" : err.c_str());
        return 1;
    }
    const auto labels = load_labels(labels_path);
    app::log("detections %s -> objects %s (%zu labels)", net::to_string(*in_hp).c_str(),
             net::to_string(*out_hp).c_str(), labels.size());

    vision::Tracker tracker(tp);
    int64_t last_t = 0;
    uint64_t frames = 0, bad = 0, tracks_out = 0;
    Window lat(512);
    int64_t next_stats = mono_ns() + int64_t(stats_every * 1e9);
    std::vector<char> buf(64 * 1024);
    while (!app::g_stop.load()) {
        pollfd pf{in_fd, POLLIN, 0};
        poll(&pf, 1, 100);
        for (int k = 0; k < 64 && (pf.revents & POLLIN); ++k) {
            const ssize_t n = recv(in_fd, buf.data(), buf.size(), 0);
            if (n <= 0) break;
            const int64_t t_in = mono_ns();
            auto df = vision::parse_detections(std::string_view(buf.data(), size_t(n)));
            if (!df) {
                ++bad;
                continue;
            }
            df->dets.erase(std::remove_if(df->dets.begin(), df->dets.end(),
                                          [&](const vision::Det& d) { return d.score < min_score; }),
                           df->dets.end());
            const int64_t t = df->t_ns > 0 ? df->t_ns : t_in;
            float dt = last_t > 0 ? float(double(t - last_t) / 1e9) : 1.f / 30.f;
            if (!(dt > 0.f) || dt > 1.f) dt = 1.f / 30.f;  // clock reset or long gap: assume nominal
            last_t = t;
            const auto tracks = tracker.update(df->dets, dt);
            const std::string js = vision::objects_json(t, df->w, df->h, tracks, labels);
            (void)!send(out_fd, js.data(), js.size(), 0);
            ++frames;
            tracks_out += tracks.size();
            lat.add(double(mono_ns() - t_in) / 1e3);
        }
        const int64_t now = mono_ns();
        if (now >= next_stats) {
            next_stats = now + int64_t(stats_every * 1e9);
            const Summary s = lat.summary();
            app::log("frames %llu bad %llu | live tracks %zu | update p50 %.0f us p99 %.0f us",
                     (unsigned long long)frames, (unsigned long long)bad, tracker.all().size(), s.p50, s.p99);
            lat.clear();
        }
    }
    (void)tracks_out;
    return 0;
}
