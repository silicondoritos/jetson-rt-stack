// =============================================================================
// jrt-synth   synthetic camera: raw I420 frames with a visual timestamp
// =============================================================================
// Stands in for a camera so the whole chain (encoder, push, relay, viewer,
// tracker, overlay) can run and be MEASURED on any machine:
//   * a scrolling background (real motion, so the encoder spends real bits);
//   * a few moving, bouncing objects;
//   * a visual timestamp (stamp.hpp) carrying the wall clock at the moment the
//     frame is handed to the encoder, for pixel-to-pixel latency.
// --dets udp://ADDR also emits noisy "detections" of those objects (jitter,
// misses, false positives, range from apparent size) as detection JSON, so
// jrt-track and the overlay are exercised without a model.
//
//   jrt-synth --size 1280x720 --fps 30 | ffmpeg -f rawvideo -pix_fmt yuv420p ...
// =============================================================================
#include <unistd.h>

#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/net.hpp"
#include "jrt/stamp.hpp"
#include "jrt/vision/objects.hpp"

using namespace jrt;

namespace {

struct Obj {
    float x, y, w, h, vx, vy;
    int cls;
    uint8_t shade;
};

bool parse_size(const std::string& s, int& w, int& h) {
    return std::sscanf(s.c_str(), "%dx%d", &w, &h) == 2 && w >= 160 && h >= 120 && w % 2 == 0 && h % 2 == 0 &&
           w <= 7680 && h <= 4320;
}

}  // namespace

int main(int argc, char** argv) {
    app::set_tag("synth");
    app::Args a(argc, argv);
    int W = 1280, H = 720;
    const std::string size = a.str("size", "1280x720");
    const double fps = a.num("fps", 30);
    const double secs = a.num("secs", 0);
    int cell = int(a.integer("cell", 0));
    const std::string dets_spec = a.str("dets", "");
    const double miss = a.num("miss", 0.05);
    const long seed = a.integer("seed", 1);
    if (a.help()) {
        std::puts(
            "jrt-synth: synthetic I420 camera with a visual timestamp, to stdout\n\n"
            "  --size WxH        frame size (1280x720)\n"
            "  --fps N           frame rate (30)\n"
            "  --secs S          stop after S seconds (0 = forever)\n"
            "  --cell PX         stamp cell size (auto: width/100)\n"
            "  --dets udp://A    also send noisy detection JSON for jrt-track\n"
            "  --miss P          detection miss probability (0.05)\n"
            "  --seed N          RNG seed (1)\n");
        return 0;
    }
    if (auto u = a.unknown(); !u.empty() || !parse_size(size, W, H) || fps <= 0 || fps > 240) {
        std::fprintf(stderr, "bad arguments (see --help)\n");
        return 2;
    }
    if (cell <= 0) cell = std::max(4, W / 100);
    app::install_signal_handlers();

    int dets_fd = -1;
    if (!dets_spec.empty()) {
        std::string spec = dets_spec.rfind("udp://", 0) == 0 ? dets_spec.substr(6) : dets_spec;
        auto hp = net::parse_hostport(spec, 5602);
        std::string err;
        if (!hp || (dets_fd = net::udp_connect(*hp, err)) < 0) {
            app::log("dets: %s", err.empty() ? "bad address" : err.c_str());
            return 1;
        }
    }

    std::mt19937 rng{uint32_t(seed)};
    std::normal_distribution<float> jit(0.f, 1.5f);
    std::uniform_real_distribution<float> u01(0.f, 1.f);
    const float s = float(H) / 720.f;
    std::vector<Obj> objs = {
        {200 * s, 300 * s, 70 * s, 180 * s, 140 * s, 35 * s, 0, 200},   // "person"
        {700 * s, 420 * s, 220 * s, 110 * s, -180 * s, 0, 2, 60},       // "car"
        {500 * s, 200 * s, 90 * s, 70 * s, 90 * s, -120 * s, 16, 150},  // "dog"
    };

    const size_t ysz = size_t(W) * size_t(H), csz = ysz / 4;
    std::vector<uint8_t> frame(ysz + 2 * csz, 128);
    std::vector<char> obuf(1 << 22);
    std::setvbuf(stdout, obuf.data(), _IOFBF, obuf.size());

    const int64_t period = int64_t(1e9 / fps);
    const float dt = float(1.0 / fps);
    int64_t next = mono_ns();
    const int64_t t0 = next;
    uint64_t n = 0;
    app::log("%dx%d @ %.1f fps, stamp cell %d px%s", W, H, fps, cell, dets_fd >= 0 ? ", emitting detections" : "");
    while (!app::g_stop.load()) {
        if (secs > 0 && next - t0 >= int64_t(secs * 1e9)) break;
        // background: diagonal gradient scrolling 3 px/frame
        uint8_t* Y = frame.data();
        const int off = int(n * 3);
        for (int y = 0; y < H; ++y) {
            uint8_t* row = Y + size_t(y) * size_t(W);
            for (int x = 0; x < W; ++x) row[x] = uint8_t(64 + (((x + off) / 4 + y / 4) & 127));
        }
        // objects
        vision::DetFrame df;
        df.w = W;
        df.h = H;
        for (Obj& o : objs) {
            o.x += o.vx * dt;
            o.y += o.vy * dt;
            if (o.x < 0 || o.x + o.w > float(W)) {
                o.vx = -o.vx;
                o.x = std::clamp(o.x, 0.f, float(W) - o.w);
            }
            const float top = float(8 * cell);  // keep clear of the stamp band
            if (o.y < top || o.y + o.h > float(H)) {
                o.vy = -o.vy;
                o.y = std::clamp(o.y, top, float(H) - o.h);
            }
            for (int y = int(o.y); y < int(o.y + o.h); ++y)
                for (int x = int(o.x); x < int(o.x + o.w); ++x) {
                    const bool border = y < int(o.y) + 3 || y >= int(o.y + o.h) - 3 || x < int(o.x) + 3 ||
                                        x >= int(o.x + o.w) - 3;
                    Y[size_t(y) * size_t(W) + size_t(x)] = border ? 20 : o.shade;
                }
            if (u01(rng) >= miss) {
                vision::Det d;
                d.box = {o.x + jit(rng), o.y + jit(rng), o.x + o.w + jit(rng), o.y + o.h + jit(rng)};
                d.score = 0.6f + 0.35f * u01(rng);
                d.cls = o.cls;
                d.dist_m = 900.f * s / o.h * (1.f + 0.03f * jit(rng));  // pinhole: range ~ 1/height
                df.dets.push_back(d);
            }
        }
        if (u01(rng) < 0.02f) {  // occasional false positive
            const float x = u01(rng) * float(W - 80), y = float(8 * cell) + u01(rng) * float(H - 80 - 8 * cell);
            df.dets.push_back({{x, y, x + 60, y + 60}, 0.5f, 0, -1});
        }
        // stamp last, as close to hand-off as possible
        const int64_t wall = wall_ms();
        stamp::draw(Y, W, W, H, cell, cell, cell, 3 * cell, uint32_t(wall));
        if (std::fwrite(frame.data(), 1, frame.size(), stdout) != frame.size() || std::fflush(stdout) != 0) break;
        if (dets_fd >= 0) {
            df.t_ns = mono_ns();
            const std::string js = vision::detections_json(df);
            (void)!write(dets_fd, js.data(), js.size());
        }
        ++n;
        next += period;
        const timespec ts{time_t(next / 1'000'000'000), long(next % 1'000'000'000)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
    }
    app::log("wrote %llu frames", (unsigned long long)n);
    return 0;
}
