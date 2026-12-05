// =============================================================================
// jrt-mux   H.264 Annex-B elementary stream -> fragmented MP4 (CMAF)
// =============================================================================
// The relay's packager as a file tool: split an elementary stream into access
// units, convert them to AVCC samples and write init + fragments. Useful on
// its own (turn a camera dump into something a browser or ffprobe opens) and
// as the conformance check for fmp4.cpp: scripts/cmaf_check.sh decodes the
// output with ffmpeg and compares it with the input frame by frame.
//
//   jrt-mux --fps 30 --frag 1 < in.h264 > out.mp4      one fragment per frame (MSE-style)
//   jrt-mux --fps 30 --frag gop --init init.mp4 --seg 'seg-%d.m4s' < in.h264
// =============================================================================
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jrt/app.hpp"
#include "jrt/fmp4.hpp"
#include "jrt/h264.hpp"

using namespace jrt;

int main(int argc, char** argv) {
    app::set_tag("mux");
    app::Args a(argc, argv);
    const double fps = a.num("fps", 30);
    const std::string frag = a.str("frag", "gop");
    const std::string init_path = a.str("init", "");
    const std::string seg_pattern = a.str("seg", "");
    if (a.help() || fps <= 0) {
        std::puts(
            "jrt-mux: Annex-B H.264 on stdin -> fragmented MP4\n\n"
            "  --fps N        frame rate for sample durations (30)\n"
            "  --frag gop|N   one fragment per GOP, or per N frames (gop)\n"
            "  --init FILE    write the init segment here instead of stdout\n"
            "  --seg PATTERN  write each fragment to its own file, e.g. 'seg-%d.m4s'\n");
        return a.help() ? 0 : 2;
    }
    if (auto u = a.unknown(); !u.empty()) {
        std::fprintf(stderr, "unknown option %s\n", u.front().c_str());
        return 2;
    }
    const long per = frag == "gop" ? 0 : std::stol(frag);
    const uint32_t dur = uint32_t(double(fmp4::kTimescale) / fps + 0.5);

    std::optional<fmp4::VideoConfig> cfg;
    std::vector<fmp4::Sample> pending;
    uint32_t seq = 0;
    uint64_t dts = 0, frag_dts = 0;
    unsigned long frames = 0, fragments = 0;
    bool ok = true;

    auto write_file = [&](const std::string& path, const fmp4::Bytes& b) {
        FILE* f = path.empty() ? stdout : std::fopen(path.c_str(), "wb");
        if (!f || std::fwrite(b.data(), 1, b.size(), f) != b.size()) ok = false;
        if (f && f != stdout) std::fclose(f);
    };
    auto flush = [&] {
        if (pending.empty()) return;
        fmp4::FragmentInfo fi;
        fi.sequence = ++seq;
        fi.base_dts = frag_dts;
        const auto bytes = fmp4::fragment(fi, pending);
        if (seg_pattern.empty()) {
            write_file("", bytes);
        } else {
            char name[512];
            std::snprintf(name, sizeof name, seg_pattern.c_str(), int(seq));
            write_file(name, bytes);
        }
        ++fragments;
        pending.clear();
        frag_dts = dts;
    };

    h264::AuAssembler as([&](std::vector<uint8_t>&& au, const h264::AuInfo& info) {
        if (!cfg) {
            cfg = fmp4::config_from_annexb(au.data(), au.size());
            if (!cfg) return;  // wait for SPS + PPS
            write_file(init_path, fmp4::init_segment(*cfg));
            app::log("%s %dx%d", cfg->codec.c_str(), cfg->width, cfg->height);
        }
        if (pending.empty() && !info.idr && frames == 0) return;  // start on an IDR
        const bool cut = per > 0 ? pending.size() >= size_t(per) : (info.idr && !pending.empty());
        if (cut) flush();
        auto s = std::make_shared<fmp4::Bytes>(fmp4::avcc_from_annexb(au.data(), au.size()));
        pending.push_back({std::move(s), dur, info.idr});
        dts += dur;
        ++frames;
    });
    std::vector<uint8_t> buf(1 << 16);
    size_t n;
    while ((n = std::fread(buf.data(), 1, buf.size(), stdin)) > 0) as.feed(buf.data(), n);
    as.flush();
    flush();
    app::log("%lu frames in %lu fragments", frames, fragments);
    return ok && cfg ? 0 : 1;
}
