// =============================================================================
// jrt-push   device side: encoder output -> JRT1 frames -> relay
// =============================================================================
// Input (--in):
//   rtp://ADDR   RTP/H.264 datagrams from the encoder (recommended on device:
//                GStreamer ... ! rtph264pay ! udpsink host=127.0.0.1). Exact
//                access-unit boundaries from the marker bit, zero added delay,
//                and the encoder can never be back-pressured.
//   -            Annex-B byte stream on stdin (files, ffmpeg pipes). Correct
//                but one frame late: an AU is only known complete when the
//                next one starts (see include/jrt/h264.hpp).
//   rtsp://[user:pass@]HOST[:554]/PATH
//                an IP camera (or any RTSP server): DESCRIBE, SETUP with RTP
//                interleaved on the RTSP connection, PLAY, keep-alive; Digest
//                and Basic auth; reconnects with backoff when the camera
//                reboots or stalls (see include/jrt/rtsp.hpp).
// Optional --objects udp://ADDR: JSON object lists (from jrt-track) forwarded
// as Objects frames for the viewer overlay.
//
// Output: one TCP connection to the relay with reconnect + backoff. The send
// queue drops to the next IDR under congestion, and while disconnected every
// frame is dropped and the next IDR resumes the stream, so a dead uplink costs
// nothing upstream. Single-threaded poll loop; --cpu/--rt pin it on an
// isolated core of a jetson-rt-stack PREEMPT_RT image.
// =============================================================================
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/crc.hpp"
#include "jrt/h264.hpp"
#include "jrt/json.hpp"
#include "jrt/net.hpp"
#include "jrt/out.hpp"
#include "jrt/rtp.hpp"
#include "jrt/rtsp.hpp"
#include "jrt/stats.hpp"
#include "jrt/wire.hpp"

using namespace jrt;

namespace {

constexpr size_t kMaxObjectsJson = 32 * 1024;

enum class Link { Down, Connecting, Up };

struct Push {
    // config
    net::HostPort relay;
    std::string token, source_name, stream;
    QueuePolicy qpol;
    double stats_every = 5.0;
    int notsent_bytes = 64 * 1024;
    // relay link
    std::vector<net::Addr> addrs;  // resolved relay addresses; rotated on connect failure
    size_t addr_i = 0;
    int fd = -1;
    Link link = Link::Down;
    int64_t next_attempt = 0, backoff_ns = 250'000'000;
    wire::Reader rd{true};
    std::unique_ptr<SendQueue> q;
    bool want_out = false;
    // stream state
    bool need_key = true;
    uint32_t seq = 0;
    std::string codec, meta_json;
    // counters
    uint64_t aus = 0, keys = 0, corrupt = 0, dropped_link = 0, dropped_wait_key = 0, objects = 0, objects_bad = 0;
    uint64_t reconnects = 0;
    Rate rate;
    Bytes param_sets;  // SPS+PPS from the camera's SDP, for IDRs that arrive without them
    Bytes held;        // SPS/PPS/SEI that came as an AU of their own, for the next picture
    h264::AuInfo held_info;

    void connect_now(int64_t now) {
        std::string err;
        if (addr_i >= addrs.size()) {  // first attempt, or every address failed: resolve again
            addrs = net::resolve_tcp(relay, err);
            addr_i = 0;
            if (addrs.empty()) {
                app::log("%s", err.c_str());
                schedule_retry(now);
                return;
            }
        }
        fd = net::connect_addr(addrs[addr_i], err);
        if (fd < 0) {
            app::log("%s %s", net::to_string(relay).c_str(), err.c_str());
            ++addr_i;
            schedule_retry(now);
            return;
        }
        if (notsent_bytes > 0) net::set_notsent_lowat(fd, notsent_bytes);
        link = Link::Connecting;
        q = std::make_unique<SendQueue>(qpol);
        rd = wire::Reader(true);
        want_out = true;
    }
    void schedule_retry(int64_t now) {
        next_attempt = now + backoff_ns;
        backoff_ns = std::min<int64_t>(backoff_ns * 2, 4'000'000'000);
    }
    void drop_link(int64_t now, const char* why) {
        if (fd >= 0) close(fd);
        fd = -1;
        if (link == Link::Up) app::log("relay link down: %s", why);
        if (link == Link::Connecting) ++addr_i;  // this address did not answer: try the next one
        link = Link::Down;
        q.reset();
        need_key = true;
        schedule_retry(now);
    }
    void on_up(int64_t now) {
        link = Link::Up;
        backoff_ns = 250'000'000;
        ++reconnects;
        need_key = true;
        app::log("relay link up: %s", net::to_string(relay).c_str());
        if (!stream.empty()) {  // named stream (multi-camera relay): Open carries name + token
            const std::string open =
                "{\"stream\":" + json::escape(stream) + ",\"token\":" + json::escape(token) + "}";
            q->push_control(control_item(wire::Type::Open, reinterpret_cast<const uint8_t*>(open.data()),
                                         open.size(), false));
        } else if (!token.empty()) {
            q->push_control(control_item(wire::Type::Hello, reinterpret_cast<const uint8_t*>(token.data()),
                                         token.size(), false));
        }
        if (!meta_json.empty()) send_meta();
        (void)now;
    }
    void send_meta() {
        q->push_control(control_item(wire::Type::Meta, reinterpret_cast<const uint8_t*>(meta_json.data()),
                                     meta_json.size(), false, 3));
    }
    void flush_link(int64_t now) {
        if (link != Link::Up || !q) return;
        const FlushResult r = flush(fd, *q);
        if (r == FlushResult::Error) return drop_link(now, std::strerror(errno));
        want_out = r == FlushResult::WouldBlock;
    }

    void on_au(std::vector<uint8_t>&& au, const h264::AuInfo& info_in, bool bad) {
        const int64_t now = mono_ns();
        ++aus;
        if (bad) {
            ++corrupt;
            need_key = true;
            return;
        }
        h264::AuInfo info = info_in;
        // Parameter sets or SEI with no picture: some encoders end an "AU" after
        // the PPS (marker bit or a timestamp of its own). Forwarded alone it is a
        // frame with nothing to decode, an empty sample to a packager. Hold it
        // and put it in front of the next picture.
        if (!info.vcl) {
            if (held.size() + au.size() > 64 * 1024) held.clear();
            held.insert(held.end(), au.begin(), au.end());
            held_info.sps |= info.sps;
            held_info.pps |= info.pps;
            return;
        }
        if (!held.empty()) {
            au.insert(au.begin(), held.begin(), held.end());
            info.sps |= held_info.sps;
            info.pps |= held_info.pps;
            held.clear();
            held_info = {};
        }
        if (info.idr && !(info.sps && info.pps) && !param_sets.empty()) {
            au.insert(au.begin(), param_sets.begin(), param_sets.end());
            info.sps = info.pps = true;
        }
        if (info.sps) {
            const std::string c = h264::codec_string_from_au(au.data(), au.size());
            if (!c.empty() && c != codec) {
                codec = c;
                meta_json = "{\"codec\":\"" + codec + "\",\"source\":" + json::escape(source_name) +
                            ",\"jrt\":\"" JRT_VERSION "\"}";
                app::log("stream codec %s", codec.c_str());
                if (link == Link::Up) send_meta();
            }
        }
        rate.add(now, au.size());
        if (info.idr) ++keys;
        if (link != Link::Up) {
            ++dropped_link;
            need_key = true;
            return;
        }
        if (need_key && !info.idr) {
            ++dropped_wait_key;
            return;
        }
        need_key = false;
        wire::Header h;
        h.type = wire::Type::Video;
        h.flags = uint16_t((info.idr ? wire::flag::Key : 0) | (info.sps && info.pps ? wire::flag::Config : 0));
        h.seq = ++seq;
        h.src_ns = now;
        h.len = uint32_t(au.size());
        h.crc = crc32(au.data(), au.size());
        q->push_video(frame_item(h, std::make_shared<const Bytes>(std::move(au)), false), now);
        flush_link(now);
    }

    void on_objects(const uint8_t* p, size_t n) {
        if (n > kMaxObjectsJson || !json::parse(std::string_view(reinterpret_cast<const char*>(p), n))) {
            ++objects_bad;
            return;
        }
        ++objects;
        if (link != Link::Up) return;
        OutItem it = control_item(wire::Type::Objects, p, n, false, 2);
        q->push_control(std::move(it));
        flush_link(mono_ns());
    }

    void on_relay_bytes(int64_t now) {
        uint8_t buf[8192];
        for (;;) {
            const ssize_t n = read(fd, buf, sizeof buf);
            if (n == 0) return drop_link(now, "relay closed");
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                return drop_link(now, std::strerror(errno));
            }
            rd.feed(buf, size_t(n));
        }
        wire::Frame f;
        for (;;) {
            const wire::Status s = rd.next(f);
            if (s == wire::Status::NeedMore) break;
            if (s != wire::Status::Ok) return drop_link(now, wire::to_string(s));
            if (f.h.type == wire::Type::Ping) {
                wire::PingPayload pp;
                if (wire::decode_ping(f.payload.data(), f.payload.size(), pp))
                    q->push_control(pong_item(pp, now, false));
            }
        }
        flush_link(now);
    }

    void log_stats(int64_t now, const rtp::DepackStats* dp) {
        char rtpbuf[160] = "";
        if (dp)
            std::snprintf(rtpbuf, sizeof rtpbuf, " | rtp pkts %llu lost %llu late %llu",
                          (unsigned long long)dp->packets, (unsigned long long)dp->lost,
                          (unsigned long long)dp->late);
        app::log("in %.1f fps %.0f kbps | aus %llu keys %llu corrupt %llu | link %s q %zu KB dropped %llu "
                 "(link %llu, wait-key %llu) | objects %llu%s",
                 rate.fps(now), rate.kbps(now), (unsigned long long)aus, (unsigned long long)keys,
                 (unsigned long long)corrupt, link == Link::Up ? "up" : "down",
                 q ? q->video_bytes() / 1024 : size_t(0),
                 (unsigned long long)((q ? q->stats().video_dropped : 0) + dropped_link + dropped_wait_key),
                 (unsigned long long)dropped_link, (unsigned long long)dropped_wait_key,
                 (unsigned long long)objects, rtpbuf);
    }
};

// An RTSP camera as the source: one TCP connection, reconnect with backoff, and a watchdog for the
// camera that keeps the session open but stops sending (seen after a reboot or a network change).
struct Camera {
    rtsp::Url url;
    std::function<void(const uint8_t*, size_t)> on_rtp;
    std::function<void(const rtsp::VideoTrack&)> on_track;
    double stall_s = 5.0;
    int fd = -1;
    bool connecting = false, announced = false;
    std::unique_ptr<rtsp::Client> cl;
    std::string out;
    int64_t next_attempt = 0, backoff_ns = 500'000'000, last_rtp = 0, connected_at = 0;
    uint64_t sessions = 0, stalls = 0;

    bool want_write() const { return fd >= 0 && (connecting || !out.empty()); }
    void drop(int64_t now, std::string why) {  // by value: `why` may live inside `cl`, reset below
        if (fd >= 0) close(fd);
        fd = -1;
        cl.reset();
        out.clear();
        connecting = false;
        app::log("camera %s: %s; retry in %.1f s", url.host.c_str(), why.c_str(), double(backoff_ns) / 1e9);
        next_attempt = now + backoff_ns;
        backoff_ns = std::min<int64_t>(backoff_ns * 2, 8'000'000'000);
    }
    void connect_now(int64_t now) {
        std::string err;
        const auto addrs = net::resolve_tcp({url.host, url.port}, err);
        if (addrs.empty()) return drop(now, err);
        fd = net::connect_addr(addrs.front(), err, 1 << 20);
        if (fd < 0) return drop(now, err);
        connecting = true;
        connected_at = now;
    }
    void flush(int64_t now) {
        if (cl && cl->has_output()) out += cl->take_output();
        while (!out.empty()) {
            const ssize_t n = write(fd, out.data(), out.size());
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                if (errno == EINTR) continue;
                return drop(now, std::strerror(errno));
            }
            out.erase(0, size_t(n));
        }
    }
    void on_writable(int64_t now) {
        if (connecting) {
            int soerr = 0;
            socklen_t len = sizeof soerr;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
            if (soerr != 0) return drop(now, std::strerror(soerr));
            connecting = false;
            announced = false;
            last_rtp = now;
            cl = std::make_unique<rtsp::Client>(url, [this](const uint8_t* p, size_t n) {
                last_rtp = mono_ns();
                on_rtp(p, n);
            });
            cl->start(now);
        }
        flush(now);
    }
    void on_readable(int64_t now) {
        uint8_t buf[64 * 1024];
        for (int k = 0; k < 16 && fd >= 0; ++k) {
            const ssize_t n = read(fd, buf, sizeof buf);
            if (n == 0) return drop(now, "the camera closed the connection");
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                return drop(now, std::strerror(errno));
            }
            cl->feed(buf, size_t(n), now);
            if (cl->state() == rtsp::Client::State::Failed) return drop(now, cl->error());
            if (!announced && cl->state() == rtsp::Client::State::Playing) {
                announced = true;
                ++sessions;
                backoff_ns = 500'000'000;
                app::log("camera %s: playing, payload type %d, %zu bytes of parameter sets in the SDP, session "
                         "timeout %.0f s",
                         url.host.c_str(), cl->track()->pt, cl->track()->param_sets.size(), cl->session_timeout_s());
                on_track(*cl->track());
            }
        }
        if (fd >= 0) flush(now);
    }
    void tick(int64_t now) {
        if (fd < 0) {
            if (now >= next_attempt) connect_now(now);
            return;
        }
        if (connecting) {
            if (now - connected_at > 5'000'000'000) drop(now, "connect timed out");
            return;
        }
        if (now - last_rtp > int64_t(stall_s * 1e9)) {
            ++stalls;
            return drop(now, "no video for " + std::to_string(int(stall_s)) + " s");
        }
        cl->tick(now);
        flush(now);
    }
    void bye() {
        if (fd < 0 || !cl) return;
        const std::string t = cl->teardown();
        if (!t.empty()) (void)!write(fd, t.data(), t.size());
        close(fd);
        fd = -1;
    }
};

std::optional<net::HostPort> udp_spec(const std::string& s, uint16_t def) {
    const std::string pfx = "udp://", rpfx = "rtp://";
    std::string rest = s;
    if (s.rfind(pfx, 0) == 0) rest = s.substr(pfx.size());
    else if (s.rfind(rpfx, 0) == 0) rest = s.substr(rpfx.size());
    return net::parse_hostport(rest, def);
}

void usage() {
    std::puts(
        "jrt-push: encoder output -> JRT1 -> relay\n\n"
        "  --in rtp://ADDR|-     RTP/H.264 on UDP (127.0.0.1:5600) or Annex-B on stdin\n"
        "  --in rtsp://[USER:PASS@]HOST[:554]/PATH   an IP camera (RTP over the RTSP connection)\n"
        "  --stall-s N           reconnect to the camera after N s without video (5)\n"
        "  --relay HOST:PORT     relay ingest                       (127.0.0.1:7000)\n"
        "  --objects udp://ADDR  forward object JSON for the overlay (off)\n"
        "  --token SECRET        shared secret if the relay requires one\n"
        "  --stream NAME         publish as this stream (default: the relay's \"live\")\n"
        "  --name TEXT           source name shown by viewers       (hostname)\n"
        "  --max-queue-ms N      uplink staleness bound             (200)\n"
        "  --max-queue-kb N      uplink byte bound                  (2048)\n"
        "  --notsent-kb N        kernel unsent cap on the uplink    (64)\n"
        "  --stats-every S       log interval                       (5)\n"
        "  --cpu N --rt PRIO     pin + SCHED_FIFO (see docs/JRT_TOOLKIT.md)\n");
}

}  // namespace

int main(int argc, char** argv) {
    app::set_tag("push");
    app::Args a(argc, argv);
    Push p;
    const std::string in = a.str("in", "rtp://127.0.0.1:5600");
    const auto relay = net::parse_hostport(a.str("relay", "127.0.0.1:7000"), 7000);
    const std::string objects_spec = a.str("objects", "");
    p.token = a.str("token", "");
    p.stream = a.str("stream", "");
    char host[256] = "device";
    gethostname(host, sizeof host - 1);
    p.source_name = a.str("name", host);
    p.qpol.max_age_ns = int64_t(a.num("max-queue-ms", 200) * 1e6);
    p.qpol.max_bytes = size_t(a.num("max-queue-kb", 2048) * 1024);
    p.stats_every = a.num("stats-every", 5.0);
    p.notsent_bytes = int(a.num("notsent-kb", 64) * 1024);
    const double stall_s = a.num("stall-s", 5.0);
    if (a.help()) {
        usage();
        return 0;
    }
    app::apply_rt(a);
    if (auto u = a.unknown(); !u.empty()) {
        std::fprintf(stderr, "unknown option %s (see --help)\n", u.front().c_str());
        return 2;
    }
    if (!relay) {
        std::fprintf(stderr, "bad --relay\n");
        return 2;
    }
    p.relay = *relay;
    app::install_signal_handlers();
    app::log("jrt %s (%s)", JRT_VERSION, JRT_GIT_REV);

    // input
    int in_fd = -1;
    const bool use_rtsp = in.rfind("rtsp://", 0) == 0;
    const bool use_rtp = in != "-";  // RTP packets either way: UDP datagrams, or interleaved from a camera
    std::string err;
    Camera cam;
    if (use_rtsp) {
        const auto u = rtsp::parse_url(in);
        if (!u) {
            std::fprintf(stderr, "bad --in (rtsp://[user:pass@]host[:port]/path)\n");
            return 2;
        }
        cam.url = *u;
        cam.stall_s = stall_s;
        app::log("input rtsp %s%s", u->request.c_str(), u->user.empty() ? "" : " (with credentials)");
    } else if (use_rtp) {
        auto hp = udp_spec(in, 5600);
        if (!hp) {
            std::fprintf(stderr, "bad --in %s\n", in.c_str());
            return 2;
        }
        in_fd = net::bind_udp(*hp, 4 << 20, err);
        if (in_fd < 0) {
            app::log("%s", err.c_str());
            return 1;
        }
        app::log("input rtp/h264 on udp %s", net::to_string(*hp).c_str());
    } else {
        in_fd = STDIN_FILENO;
        net::set_nonblock(in_fd);
        app::log("input annex-b on stdin (adds one frame of assembly latency; prefer rtp:// on device)");
    }
    int obj_fd = -1;
    if (!objects_spec.empty()) {
        auto hp = udp_spec(objects_spec, 5601);
        if (!hp || (obj_fd = net::bind_udp(*hp, 1 << 20, err)) < 0) {
            app::log("objects: %s", err.empty() ? "bad address" : err.c_str());
            return 1;
        }
        app::log("objects json on udp %s", net::to_string(*hp).c_str());
    }

    rtp::H264Depacketizer depack([&](std::vector<uint8_t>&& au, const h264::AuInfo& info, uint32_t, bool bad) {
        p.on_au(std::move(au), info, bad);
    });
    h264::AuAssembler assembler([&](std::vector<uint8_t>&& au, const h264::AuInfo& info) {
        p.on_au(std::move(au), info, false);
    });

    cam.on_rtp = [&](const uint8_t* d, size_t len) {
        rtp::Packet pk;
        if (rtp::parse(d, len, pk) && cam.cl && cam.cl->track() && pk.pt == cam.cl->track()->pt) depack.push(pk);
    };
    cam.on_track = [&](const rtsp::VideoTrack& t) {
        p.param_sets = t.param_sets;
        depack.restart();  // a new session numbers its packets from wherever the camera likes
    };

    int64_t next_stats = mono_ns() + int64_t(p.stats_every * 1e9);
    bool in_eof = false;
    std::vector<uint8_t> buf(64 * 1024);
    while (!app::g_stop.load()) {
        const int64_t now = mono_ns();
        if (p.link == Link::Down && now >= p.next_attempt) p.connect_now(now);

        if (use_rtsp) cam.tick(now);

        pollfd pf[4];
        int n = 0;
        int i_in = -1, i_rel = -1, i_obj = -1, i_cam = -1;
        if (use_rtsp && cam.fd >= 0) {
            pf[n] = {cam.fd, short(POLLIN | (cam.want_write() ? POLLOUT : 0)), 0};
            i_cam = n++;
        }
        if (!in_eof && !use_rtsp) {
            pf[n] = {in_fd, POLLIN, 0};
            i_in = n++;
        }
        if (p.fd >= 0) {
            pf[n] = {p.fd, short(POLLIN | ((p.want_out || p.link == Link::Connecting) ? POLLOUT : 0)), 0};
            i_rel = n++;
        }
        if (obj_fd >= 0) {
            pf[n] = {obj_fd, POLLIN, 0};
            i_obj = n++;
        }
        const int rc = poll(pf, nfds_t(n), 50);
        if (rc < 0 && errno != EINTR) break;
        const int64_t t = mono_ns();

        if (i_rel >= 0 && pf[i_rel].revents) {
            if (p.link == Link::Connecting) {
                int soerr = 0;
                socklen_t len = sizeof soerr;
                getsockopt(p.fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
                if (soerr != 0) {
                    app::log("connect %s: %s", net::to_string(p.relay).c_str(), std::strerror(soerr));
                    p.drop_link(t, std::strerror(soerr));
                } else if (pf[i_rel].revents & POLLOUT) {
                    p.on_up(t);
                }
            }
            if (p.link == Link::Up) {
                if (pf[i_rel].revents & (POLLERR | POLLHUP)) p.drop_link(t, "socket error");
                else {
                    if (pf[i_rel].revents & POLLIN) p.on_relay_bytes(t);
                    if (p.link == Link::Up) p.flush_link(t);
                }
            }
        }
        if (i_cam >= 0 && pf[i_cam].revents) {
            if (pf[i_cam].revents & POLLOUT) cam.on_writable(t);
            if (cam.fd >= 0 && !cam.connecting && (pf[i_cam].revents & (POLLIN | POLLHUP | POLLERR))) cam.on_readable(t);
        }
        if (i_in >= 0 && (pf[i_in].revents & (POLLIN | POLLHUP))) {
            for (int k = 0; k < 256; ++k) {
                ssize_t got;
                if (use_rtp) got = recv(in_fd, buf.data(), buf.size(), 0);
                else got = read(in_fd, buf.data(), buf.size());
                if (got < 0) break;
                if (got == 0) {
                    if (!use_rtp) {
                        assembler.flush();
                        in_eof = true;
                        app::log("stdin closed");
                    }
                    break;
                }
                if (use_rtp) {
                    rtp::Packet pk;
                    if (rtp::parse(buf.data(), size_t(got), pk)) depack.push(pk);
                } else {
                    assembler.feed(buf.data(), size_t(got));
                }
            }
        }
        if (i_obj >= 0 && (pf[i_obj].revents & POLLIN)) {
            for (int k = 0; k < 64; ++k) {
                const ssize_t got = recv(obj_fd, buf.data(), buf.size(), 0);
                if (got <= 0) break;
                p.on_objects(buf.data(), size_t(got));
            }
        }
        if (t >= next_stats) {
            next_stats = t + int64_t(p.stats_every * 1e9);
            p.log_stats(t, use_rtp ? &depack.stats() : nullptr);
        }
        // stdin finished and everything sent: exit cleanly (file/pipe sources)
        if (in_eof && (!p.q || p.q->empty())) break;
    }
    p.log_stats(mono_ns(), use_rtp ? &depack.stats() : nullptr);
    cam.bye();
    return 0;
}
