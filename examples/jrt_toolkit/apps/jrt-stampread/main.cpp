// =============================================================================
// jrt-stampread   read raw decoded frames, decode visual timestamps, report
// =============================================================================
// The far end of a pixel-to-pixel measurement: feed it the DECODED output of
// the chain (gray or I420 raw frames on stdin, e.g. from `ffmpeg ... -f rawvideo
// -pix_fmt gray -`), it decodes the stamp in each frame and reports
// now - stamp. Stamp writer and reader must share a wall clock (same host);
// see docs/JRT_TOOLKIT.md, "Measuring latency", for what this does and does not include.
// =============================================================================
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/stamp.hpp"
#include "jrt/stats.hpp"

using namespace jrt;

int main(int argc, char** argv) {
    app::set_tag("stampread");
    app::Args a(argc, argv);
    int W = 0, H = 0;
    const std::string size = a.str("size", "1280x720");
    const std::string fmt = a.str("fmt", "gray");
    const long skip = a.integer("skip", 30);
    const std::string json_path = a.str("json", "");
    const double report = a.num("report-every", 2.0);
    if (a.help()) {
        std::puts(
            "jrt-stampread: decode visual timestamps from raw frames on stdin\n\n"
            "  --size WxH       frame size (1280x720)\n"
            "  --fmt gray|yuv420p\n"
            "  --skip N         ignore the first N frames in the summary (30)\n"
            "  --json FILE      write the summary JSON here\n");
        return 0;
    }
    if (auto u = a.unknown(); !u.empty() || std::sscanf(size.c_str(), "%dx%d", &W, &H) != 2 || W <= 0 || H <= 0 ||
                              (fmt != "gray" && fmt != "yuv420p")) {
        std::fprintf(stderr, "bad arguments (see --help)\n");
        return 2;
    }
    app::install_signal_handlers();
    const size_t ysz = size_t(W) * size_t(H);
    const size_t fsz = fmt == "gray" ? ysz : ysz + ysz / 2;
    std::vector<uint8_t> f(fsz);
    Window all(1u << 20);  // exact percentiles
    Window win(512);
    uint64_t frames = 0, decoded = 0, failed = 0, negative = 0;
    int64_t next_report = mono_ns() + int64_t(report * 1e9);
    while (!app::g_stop.load()) {
        if (std::fread(f.data(), 1, fsz, stdin) != fsz) break;
        const int64_t now = wall_ms();
        ++frames;
        auto v = stamp::decode(f.data(), W, W, H, 2, 2);
        if (!v) {
            ++failed;
            continue;
        }
        ++decoded;
        const int32_t age = stamp::age_ms(now, *v);
        if (age < 0) ++negative;  // clocks not shared: the measurement is invalid
        win.add(age);
        if (int64_t(frames) > skip) all.add(age);
        const int64_t m = mono_ns();
        if (m >= next_report) {
            next_report = m + int64_t(report * 1e9);
            const Summary s = win.summary();
            app::log("pixel-to-pixel p50 %.0f p95 %.0f max %.0f ms | decoded %llu/%llu", s.p50, s.p95, s.max,
                     (unsigned long long)decoded, (unsigned long long)frames);
            win.clear();
        }
    }
    char head[256];
    std::snprintf(head, sizeof head, "{\"frames\":%llu,\"decoded\":%llu,\"undecodable\":%llu,\"negative\":%llu,",
                  (unsigned long long)frames, (unsigned long long)decoded, (unsigned long long)failed,
                  (unsigned long long)negative);
    const std::string js = std::string(head) + "\"pixel_to_pixel_ms\":" + to_json(all.summary()) + "}";
    if (!json_path.empty())
        if (FILE* jf = std::fopen(json_path.c_str(), "w")) {
            std::fprintf(jf, "%s\n", js.c_str());
            std::fclose(jf);
        }
    std::fprintf(stderr, "%s\n", js.c_str());
    return negative ? 3 : 0;
}
