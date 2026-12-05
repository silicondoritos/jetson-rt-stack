// =============================================================================
// jrt-sub   JRT1 subscriber: measure per-hop latency, optionally dump Annex-B
// =============================================================================
// Connects to the relay's --sub port, keeps its own clock sync with the relay,
// and for every live (non-Catchup) video frame computes:
//   uplink   device -> relay   (stamped by the relay, from its device clock sync)
//   downlink relay  -> here    (our clock sync with the relay)
//   total    device -> here    (uplink + downlink)
// --out - writes the Annex-B stream to stdout (pipe into ffplay/ffmpeg).
// --slow-ms N sleeps after every frame to impersonate a slow viewer, which is
// how the per-viewer drop-to-IDR isolation is demonstrated (docs/JRT_TOOLKIT.md, "Where the queue actually is").
// A JSON summary is printed at exit (stderr, or --json FILE).
// =============================================================================
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/clocksync.hpp"
#include "jrt/json.hpp"
#include "jrt/net.hpp"
#include "jrt/out.hpp"
#include "jrt/stats.hpp"
#include "jrt/wire.hpp"

using namespace jrt;

int main(int argc, char** argv) {
    app::set_tag("sub");
    app::Args a(argc, argv);
    const auto relay = net::parse_hostport(a.str("relay", "127.0.0.1:7001"), 7001);
    const std::string token = a.str("token", "");
    const std::string stream_name = a.str("stream", "");
    const std::string out = a.str("out", "");
    const std::string json_path = a.str("json", "");
    const double secs = a.num("secs", 0);
    const double slow_ms = a.num("slow-ms", 0);
    const double warmup = a.num("warmup", 1.0);
    const double report = a.num("report-every", 2.0);
    const int rcvbuf = int(a.num("rcvbuf-kb", 0) * 1024);
    if (a.help()) {
        std::puts(
            "jrt-sub: subscribe to a relay and measure latency\n\n"
            "  --relay HOST:PORT  relay subscriber port (127.0.0.1:7001)\n"
            "  --token SECRET     if the relay requires one\n"
            "  --stream NAME      subscribe to this stream (default: \"live\")\n"
            "  --out -|FILE       write Annex-B video (stdout or file)\n"
            "  --secs S           stop after S seconds (0 = until Ctrl-C)\n"
            "  --warmup S         ignore the first S seconds in the summary (1)\n"
            "  --slow-ms N        sleep N ms per frame (simulate a slow viewer)\n"
            "  --rcvbuf-kb N      cap SO_RCVBUF (model a constrained path with --slow-ms)\n"
            "  --json FILE        write the summary JSON here\n");
        return 0;
    }
    if (auto u = a.unknown(); !u.empty() || !relay) {
        std::fprintf(stderr, "bad option %s (see --help)\n", u.empty() ? "--relay" : u.front().c_str());
        return 2;
    }
    app::install_signal_handlers();

    FILE* sink = nullptr;
    if (out == "-") sink = stdout;
    else if (!out.empty() && !(sink = std::fopen(out.c_str(), "wb"))) {
        std::perror(out.c_str());
        return 1;
    }

    std::string err;
    const int fd = net::connect_tcp_wait(*relay, err, rcvbuf, 3000);
    if (fd < 0) {
        app::log("%s", err.c_str());
        return 1;
    }
    app::log("connected to %s", net::to_string(*relay).c_str());

    SendQueue q;
    if (!stream_name.empty()) {
        const std::string open =
            "{\"stream\":" + json::escape(stream_name) + ",\"token\":" + json::escape(token) + "}";
        q.push_control(control_item(wire::Type::Open, reinterpret_cast<const uint8_t*>(open.data()), open.size(), false));
    } else if (!token.empty()) {
        q.push_control(control_item(wire::Type::Hello, reinterpret_cast<const uint8_t*>(token.data()), token.size(), false));
    }
    wire::Reader rd(true);
    ClockSync sync;
    Window up_h(1u << 20), down_h(1u << 20), total_h(1u << 20);  // exact percentiles (~9 h at 30 fps)
    Window up_w(1024), down_w(1024), total_w(1024);
    Jitter jitter;
    Rate rate;
    uint64_t frames = 0, keys = 0, catchup = 0, disconts = 0, seq_gaps = 0, uplink_unknown = 0, objects = 0;
    uint32_t last_seq = 0;
    bool have_seq = false, got_meta = false;
    std::string last_stats;
    const int64_t t0 = mono_ns();
    int64_t next_ping = 0, next_report = t0 + int64_t(report * 1e9);
    uint32_t ping_id = 0;
    std::vector<uint8_t> buf(256 * 1024);

    auto print_window = [&](int64_t now) {
        const Summary u = up_w.summary(), d = down_w.summary(), t = total_w.summary();
        app::log("%.1f fps %.0f kbps | uplink p50 %.2f | downlink p50 %.2f p95 %.2f | total p50 %.2f p95 %.2f "
                 "max %.2f ms | discont %llu | rtt %.2f ms",
                 rate.fps(now), rate.kbps(now), u.p50, d.p50, d.p95, t.p50, t.p95, t.max,
                 (unsigned long long)disconts, sync.valid() ? double(sync.rtt_ns()) / 1e6 : -1.0);
        up_w.clear();
        down_w.clear();
        total_w.clear();
    };

    bool ok = true;
    while (!app::g_stop.load()) {
        const int64_t now = mono_ns();
        if (secs > 0 && now - t0 > int64_t(secs * 1e9)) break;
        if (now >= next_ping) {
            next_ping = now + 250'000'000;
            q.push_control(ping_item(++ping_id, now, false));
        }
        const FlushResult fr = flush(fd, q);
        if (fr == FlushResult::Error) {
            app::log("write: %s", std::strerror(errno));
            ok = false;
            break;
        }
        pollfd pf{fd, short(POLLIN | (fr == FlushResult::WouldBlock ? POLLOUT : 0)), 0};
        if (poll(&pf, 1, 50) < 0 && errno != EINTR) break;
        if (!(pf.revents & (POLLIN | POLLHUP | POLLERR))) {
            if (now >= next_report) {
                next_report = now + int64_t(report * 1e9);
                print_window(now);
            }
            continue;
        }
        const ssize_t n = read(fd, buf.data(), buf.size());
        if (n == 0) {
            app::log("relay closed the connection");
            break;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            app::log("read: %s", std::strerror(errno));
            ok = false;
            break;
        }
        const int64_t rx = mono_ns();
        rd.feed(buf.data(), size_t(n));
        wire::Frame f;
        for (;;) {
            const wire::Status s = rd.next(f);
            if (s == wire::Status::NeedMore) break;
            if (s != wire::Status::Ok) {
                app::log("protocol error: %s", wire::to_string(s));
                ok = false;
                goto done;
            }
            switch (f.h.type) {
                case wire::Type::Pong: {
                    wire::PingPayload pp;
                    if (wire::decode_ping(f.payload.data(), f.payload.size(), pp)) sync.add(pp.t1, pp.t2, pp.t3, rx);
                    break;
                }
                case wire::Type::Meta:
                    if (!got_meta)
                        app::log("meta %.*s", int(f.payload.size()), reinterpret_cast<const char*>(f.payload.data()));
                    got_meta = true;
                    break;
                case wire::Type::Objects:
                    ++objects;
                    break;
                case wire::Type::Stats:
                    last_stats.assign(f.payload.begin(), f.payload.end());
                    break;
                case wire::Type::Video: {
                    if (sink) std::fwrite(f.payload.data(), 1, f.payload.size(), sink);
                    if (f.h.flags & wire::flag::Catchup) {
                        ++catchup;
                        break;
                    }
                    ++frames;
                    if (f.h.flags & wire::flag::Key) ++keys;
                    if (f.h.flags & wire::flag::Discont) ++disconts;
                    if (have_seq && f.h.seq != last_seq + 1 && !(f.h.flags & wire::flag::Discont)) ++seq_gaps;
                    last_seq = f.h.seq;
                    have_seq = true;
                    rate.add(rx, f.payload.size());
                    if (!sync.valid()) break;
                    const double down = double(rx - sync.to_local(f.h.relay_ns)) / 1e6;
                    jitter.add(double(f.h.relay_ns) / 1e6, double(rx) / 1e6);
                    const bool measure = rx - t0 > int64_t(warmup * 1e9);
                    down_w.add(down);
                    if (measure) down_h.add(down);
                    if (f.h.uplink_us >= 0) {
                        const double up = f.h.uplink_us / 1000.0;
                        up_w.add(up);
                        total_w.add(up + down);
                        if (measure) {
                            up_h.add(up);
                            total_h.add(up + down);
                        }
                    } else {
                        ++uplink_unknown;
                    }
                    if (slow_ms > 0) std::this_thread::sleep_for(std::chrono::microseconds(int64_t(slow_ms * 1000)));
                    break;
                }
                default: break;
            }
        }
        if (sink) std::fflush(sink);
        if (rx >= next_report) {
            next_report = rx + int64_t(report * 1e9);
            print_window(rx);
        }
    }
done:
    const double dur = double(mono_ns() - t0) / 1e9;
    char head[512];
    std::snprintf(head, sizeof head,
                  "{\"duration_s\":%.2f,\"frames\":%llu,\"keyframes\":%llu,\"catchup_frames\":%llu,"
                  "\"discontinuities\":%llu,\"seq_gaps\":%llu,\"uplink_unknown\":%llu,\"objects_msgs\":%llu,\"slow_ms\":%.1f,"
                  "\"jitter_ms\":%.3f,\"rtt_ms\":%.3f,",
                  dur, (unsigned long long)frames, (unsigned long long)keys, (unsigned long long)catchup,
                  (unsigned long long)disconts, (unsigned long long)seq_gaps, (unsigned long long)uplink_unknown,
                  (unsigned long long)objects, slow_ms, jitter.value(), sync.valid() ? double(sync.rtt_ns()) / 1e6 : -1.0);
    std::string js = head;
    js += "\"uplink_ms\":" + to_json(up_h.summary()) + ",\"downlink_ms\":" + to_json(down_h.summary()) +
          ",\"total_ms\":" + to_json(total_h.summary());
    if (!last_stats.empty()) js += ",\"relay_stats\":" + last_stats;
    js += "}";
    if (!json_path.empty()) {
        if (FILE* jf = std::fopen(json_path.c_str(), "w")) {
            std::fprintf(jf, "%s\n", js.c_str());
            std::fclose(jf);
        }
    }
    std::fprintf(stderr, "%s\n", js.c_str());
    if (sink && sink != stdout) std::fclose(sink);
    close(fd);
    return ok ? 0 : 1;
}
