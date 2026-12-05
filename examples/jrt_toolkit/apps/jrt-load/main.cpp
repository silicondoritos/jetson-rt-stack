// =============================================================================
// jrt-load   many cameras and viewers against one relay, from one process
// =============================================================================
// Replays a pre-encoded H.264 elementary stream (Annex-B, looped) as N
// publishers named PREFIX000..PREFIXnnn at the stream's frame rate, each
// starting at its own phase in the frame period (real cameras are not
// synchronized), and optionally K JRT1 subscribers per stream. Publishers and
// subscribers share this process's monotonic clock, so a frame's end-to-end
// latency through the relay (publisher write -> relay -> subscriber read) is
// exact with no clock sync, wherever the relay runs.
//
// It reports every second, and as JSON at the end: publish and receive
// rates, latency percentiles, sequence gaps, publisher back-pressure drops.
// The relay's CPU and memory are the bench script's job (scripts/scale_bench.sh).
//
// One thread, one Poller: N + N*K sockets. Writes that the kernel will not
// take are buffered per publisher up to --pub-buffer-kb, then the publisher
// drops to the next IDR, exactly as jrt-push does on a congested link.
// =============================================================================
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/crc.hpp"
#include "jrt/h264.hpp"
#include "jrt/json.hpp"
#include "jrt/net.hpp"
#include "jrt/poller.hpp"
#include "jrt/stats.hpp"
#include "jrt/wire.hpp"

using namespace jrt;

namespace {

struct Au {
    std::vector<uint8_t> bytes;
    bool idr = false, config = false;
};

std::vector<Au> load_annexb(const std::string& path) {
    std::vector<Au> aus;
    FILE* f = path == "-" ? stdin : std::fopen(path.c_str(), "rb");
    if (!f) return aus;
    h264::AuAssembler as([&](std::vector<uint8_t>&& au, const h264::AuInfo& info) {
        if (aus.empty() && !info.idr) return;  // the loop must start on an IDR
        aus.push_back({std::move(au), info.idr, info.sps && info.pps});
    });
    std::vector<uint8_t> buf(1 << 16);
    size_t n;
    while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) as.feed(buf.data(), n);
    as.flush();
    if (f != stdin) std::fclose(f);
    return aus;
}

std::vector<uint8_t> frame(wire::Type type, uint16_t flags, uint32_t seq, int64_t src_ns, const uint8_t* p, size_t n) {
    wire::Header h;
    h.type = type;
    h.flags = flags;
    h.seq = seq;
    h.src_ns = src_ns;
    h.len = uint32_t(n);
    h.crc = crc32(p, n);
    return wire::make_frame(h, p, n);
}

std::vector<uint8_t> open_frame(const std::string& stream, const std::string& token) {
    const std::string j = "{\"stream\":" + json::escape(stream) + ",\"token\":" + json::escape(token) + "}";
    return frame(wire::Type::Open, 0, 0, 0, reinterpret_cast<const uint8_t*>(j.data()), j.size());
}

// Outgoing bytes not yet taken by the kernel.
struct Out {
    std::vector<uint8_t> buf;
    size_t off = 0;
    size_t pending() const { return buf.size() - off; }
    void append(const std::vector<uint8_t>& b) {
        if (off > 0 && off == buf.size()) buf.clear(), off = 0;
        buf.insert(buf.end(), b.begin(), b.end());
    }
    // false: the socket failed.
    bool flush(int fd) {
        while (off < buf.size()) {
            const ssize_t n = ::send(fd, buf.data() + off, buf.size() - off, MSG_NOSIGNAL_COMPAT);
            if (n > 0) { off += size_t(n); continue; }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        buf.clear();
        off = 0;
        return true;
    }
#ifdef MSG_NOSIGNAL
    static constexpr int MSG_NOSIGNAL_COMPAT = MSG_NOSIGNAL;
#else
    static constexpr int MSG_NOSIGNAL_COMPAT = 0;  // SIGPIPE is ignored process-wide (install_signal_handlers)
#endif
};

struct Peer {
    int fd = -1;
    std::string stream;
    Out out;
    wire::Reader rd{false};  // CRCs cost CPU here, not in the relay; the relay verifies ingest
    bool up = false;
    bool is_sub = false;
};

struct Pub : Peer {
    size_t next_au = 0;
    uint32_t seq = 0;
    int64_t next_ns = 0;
    bool need_key = false;
    uint64_t sent = 0, dropped = 0;
};

struct Sub : Peer {
    uint32_t last_seq = 0;
    uint64_t frames = 0, gaps = 0, disconts = 0;
};

void answer_pings(Peer& p, int64_t now, bool& failed) {
    wire::Frame f;
    for (;;) {
        const wire::Status s = p.rd.next(f);
        if (s == wire::Status::NeedMore) return;
        if (s != wire::Status::Ok) { failed = true; return; }
        if (f.h.type != wire::Type::Ping) continue;
        wire::PingPayload pp;
        if (!wire::decode_ping(f.payload.data(), f.payload.size(), pp)) continue;
        pp.t2 = pp.t3 = now;
        uint8_t b[wire::kPingSize];
        wire::encode_ping(pp, b);
        p.out.append(frame(wire::Type::Pong, 0, pp.id, 0, b, sizeof b));
    }
}

}  // namespace

int main(int argc, char** argv) {
    app::set_tag("load");
    app::Args a(argc, argv);
    if (a.help()) {
        std::printf(
            "jrt-load: many publishers (and viewers) against one relay\n\n"
            "  --in FILE            H.264 Annex-B to loop (- = stdin)      (required)\n"
            "  --relay HOST:PORT    relay ingest                          (127.0.0.1:7000)\n"
            "  --sub HOST:PORT      relay subscriber port                 (127.0.0.1:7001)\n"
            "  --streams N          publishers                            (16)\n"
            "  --subs-per-stream K  JRT1 viewers per stream               (1)\n"
            "  --prefix P           stream names P000..                   (cam)\n"
            "  --fps F              frame rate of the file                (30)\n"
            "  --secs S             run time, 0 = until Ctrl-C            (30)\n"
            "  --ramp-ms N          spread connects over N ms             (1000)\n"
            "  --pub-buffer-kb N    per-publisher send buffer, then drop to IDR (1024)\n"
            "  --token SECRET       if the relay requires one\n"
            "  --json FILE          write the summary here (default stderr)\n");
        return 0;
    }
    const std::string in = a.str("in", "");
    const auto relay = net::parse_hostport(a.str("relay", "127.0.0.1:7000"), 7000);
    const auto subp = net::parse_hostport(a.str("sub", "127.0.0.1:7001"), 7001);
    const int nstreams = int(std::clamp(a.integer("streams", 16), 1L, 4096L));
    const int kper = int(std::clamp(a.integer("subs-per-stream", 1), 0L, 64L));
    const std::string prefix = a.str("prefix", "cam");
    const double fps = std::clamp(a.num("fps", 30), 1.0, 240.0);
    const double secs = a.num("secs", 30);
    const int64_t ramp_ns = int64_t(std::max(0.0, a.num("ramp-ms", 1000))) * 1'000'000;
    const size_t pub_cap = size_t(std::max(16L, a.integer("pub-buffer-kb", 1024))) << 10;
    const std::string token = a.str("token", "");
    const std::string json_path = a.str("json", "");
    for (const auto& u : a.unknown()) app::log("unknown option --%s (see --help)", u.c_str());
    if (in.empty() || !relay || !subp) {
        app::log("need --in FILE.h264 (and valid --relay/--sub); see --help");
        return 2;
    }
    app::install_signal_handlers();
    app::log("jrt %s (%s)", JRT_VERSION, JRT_GIT_REV);

    const std::vector<Au> aus = load_annexb(in);
    if (aus.empty()) {
        app::log("no decodable access units in %s", in.c_str());
        return 1;
    }
    size_t keys = 0, bytes = 0;
    for (const Au& u : aus) keys += u.idr, bytes += u.bytes.size();
    const int64_t period = int64_t(std::llround(1e9 / fps));
    app::log("%zu frames (%zu IDR) from %s, %.0f kbps per stream, %d streams x %d viewers", aus.size(), keys,
             in.c_str(), double(bytes) * 8 / (double(aus.size()) / fps) / 1000, nstreams, kper);

    Poller poller;
    if (!poller.ok()) return 1;
    std::vector<std::unique_ptr<Pub>> pubs;
    std::vector<std::unique_ptr<Sub>> subs;
    std::unordered_map<int, Peer*> by_fd;

    auto connect_peer = [&](Peer& p, const net::HostPort& hp) {
        std::string err;
        p.fd = net::connect_tcp_wait(hp, err, 0, 3000);
        if (p.fd < 0) {
            app::log("%s: connect %s: %s", p.stream.c_str(), net::to_string(hp).c_str(), err.c_str());
            return false;
        }
        net::set_nonblock(p.fd);
        net::set_nodelay(p.fd);
        p.up = true;
        p.out.append(open_frame(p.stream, token));
        by_fd[p.fd] = &p;
        poller.add(p.fd, true, true);
        return true;
    };
    auto close_peer = [&](Peer& p, const char* why) {
        if (p.fd < 0) return;
        if (why) app::log("%s: %s", p.stream.c_str(), why);
        poller.remove(p.fd);
        by_fd.erase(p.fd);
        ::close(p.fd);
        p.fd = -1;
        p.up = false;
    };

    char name[96];
    const int64_t t0 = mono_ns();
    for (int i = 0; i < nstreams; ++i) {
        std::snprintf(name, sizeof name, "%s%03d", prefix.c_str(), i);
        auto p = std::make_unique<Pub>();
        p->stream = name;
        // Unsynchronized cameras: connect spread over the ramp, frames at a per-camera phase.
        p->next_ns = t0 + (nstreams > 1 ? ramp_ns * i / (nstreams - 1) : 0) + period * i / nstreams;
        p->next_au = size_t(i * 7) % aus.size();
        while (!aus[p->next_au].idr) p->next_au = (p->next_au + 1) % aus.size();
        pubs.push_back(std::move(p));
    }

    LogHist lat_all(1e-2, 1e5, 50);
    Window lat_sec(1 << 16);
    uint64_t rx_sec = 0, tx_sec = 0, rx_total = 0, tx_total = 0, drop_total = 0, rx_warm = 0, tx_warm = 0;
    Summary worst_sec;
    int64_t next_log = t0 + 1'000'000'000;
    const int64_t end = secs > 0 ? t0 + int64_t(secs * 1e9) : INT64_MAX;
    const int64_t warm = t0 + ramp_ns + 2'000'000'000;  // percentiles exclude the ramp and the first GOPs
    std::vector<PollEvent> ev(256);
    std::vector<uint8_t> buf(1 << 16);

    while (!app::g_stop.load(std::memory_order_relaxed)) {
        int64_t now = mono_ns();
        if (now >= end) break;

        // --- publishers due a frame (and a connect, the first time) ---
        int64_t next_due = end;
        for (auto& pp : pubs) {
            Pub& p = *pp;
            if (p.fd < 0 && !p.up && p.sent == 0 && now >= p.next_ns) {
                if (connect_peer(p, *relay)) {
                    for (int k = 0; k < kper; ++k) {
                        auto s = std::make_unique<Sub>();
                        s->stream = p.stream;
                        s->is_sub = true;
                        if (connect_peer(*s, *subp)) subs.push_back(std::move(s));
                    }
                }
                now = mono_ns();
            }
            while (p.up && now >= p.next_ns) {
                const Au& u = aus[p.next_au];
                p.next_au = (p.next_au + 1) % aus.size();
                p.next_ns += period;
                if (p.out.pending() > pub_cap) {  // the relay is not reading: drop to the next IDR
                    p.need_key = true;
                    ++p.dropped;
                    ++drop_total;
                    continue;
                }
                if (p.need_key && !u.idr) {
                    ++p.dropped;
                    ++drop_total;
                    continue;
                }
                // Resuming after a drop: mark it, as jrt-push does, so viewers count it.
                const uint16_t flags = uint16_t((u.idr ? wire::flag::Key : 0) | (u.config ? wire::flag::Config : 0) |
                                                (p.need_key ? wire::flag::Discont : 0));
                p.need_key = false;
                p.out.append(frame(wire::Type::Video, flags, ++p.seq, now, u.bytes.data(), u.bytes.size()));
                ++p.sent;
                ++tx_sec;
                ++tx_total;
                tx_warm += now >= warm;
            }
            if (p.up && p.out.pending() && !p.out.flush(p.fd)) close_peer(p, "send failed");
            if (p.fd >= 0 || p.sent == 0) next_due = std::min(next_due, p.next_ns);  // (no reconnects: a lost publisher stays lost)
        }

        // --- wait for sockets until the next frame is due ---
        now = mono_ns();
        const int timeout = int(std::clamp<int64_t>((std::min(next_due, next_log) - now) / 1'000'000, 0, 50));
        const int n = poller.wait(ev, timeout);
        now = mono_ns();
        for (int i = 0; i < n; ++i) {
            auto it = by_fd.find(ev[size_t(i)].fd);
            if (it == by_fd.end()) continue;
            Peer& p = *it->second;
            bool failed = ev[size_t(i)].error;
            if (ev[size_t(i)].readable && !failed) {
                for (;;) {
                    const ssize_t r = ::recv(p.fd, buf.data(), buf.size(), 0);
                    if (r > 0) { p.rd.feed(buf.data(), size_t(r)); continue; }
                    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                    if (r < 0 && errno == EINTR) continue;
                    failed = true;
                    break;
                }
            }
            Sub* s = p.is_sub ? static_cast<Sub*>(&p) : nullptr;
            if (s && !failed) {
                wire::Frame f;
                for (;;) {
                    const wire::Status st = s->rd.next(f);
                    if (st == wire::Status::NeedMore) break;
                    if (st != wire::Status::Ok) { failed = true; break; }
                    if (f.h.type == wire::Type::Ping) {
                        wire::PingPayload pp;
                        if (wire::decode_ping(f.payload.data(), f.payload.size(), pp)) {
                            pp.t2 = pp.t3 = now;
                            uint8_t b[wire::kPingSize];
                            wire::encode_ping(pp, b);
                            s->out.append(frame(wire::Type::Pong, 0, pp.id, 0, b, sizeof b));
                        }
                        continue;
                    }
                    if (f.h.type != wire::Type::Video || (f.h.flags & wire::flag::Catchup)) continue;
                    if (s->last_seq && f.h.seq != s->last_seq + 1) ++s->gaps;
                    if (f.h.flags & wire::flag::Discont) ++s->disconts;
                    s->last_seq = f.h.seq;
                    ++s->frames;
                    ++rx_sec;
                    ++rx_total;
                    const double ms = double(now - f.h.src_ns) / 1e6;
                    lat_sec.add(ms);
                    if (now >= warm) lat_all.add(ms), ++rx_warm;
                }
            } else if (!failed) {
                answer_pings(p, now, failed);
            }
            if (!failed && p.out.pending() && !p.out.flush(p.fd)) failed = true;
            if (failed) close_peer(p, "connection lost");
            else if (p.fd >= 0) poller.modify(p.fd, true, p.out.pending() > 0);
        }

        if (now >= next_log) {
            next_log += 1'000'000'000;
            const Summary sm = lat_sec.summary();
            size_t up = 0, sup = 0;
            for (auto& p : pubs) up += p->up;
            for (auto& s : subs) sup += s->up;
            uint64_t gaps = 0;
            for (auto& s : subs) gaps += s->gaps;
            app::log("pubs %zu/%d  subs %zu/%zu | out %llu fps  in %llu fps | e2e p50 %.2f p95 %.2f p99 %.2f max %.2f ms | gaps %llu  pub drops %llu",
                     up, nstreams, sup, subs.size(), (unsigned long long)tx_sec, (unsigned long long)rx_sec, sm.p50,
                     sm.p95, sm.p99, sm.max, (unsigned long long)gaps, (unsigned long long)drop_total);
            if (now >= warm && sm.p99 > worst_sec.p99) worst_sec = sm;
            tx_sec = rx_sec = 0;
            lat_sec.clear();
        }
    }

    const Summary all = lat_all.summary();
    uint64_t gaps = 0, disconts = 0, sub_up = 0, pub_up = 0;
    for (auto& s : subs) gaps += s->gaps, disconts += s->disconts, sub_up += s->up;
    for (auto& p : pubs) pub_up += p->up;
    const int64_t t_end = mono_ns();
    const double dur = double(t_end - t0) / 1e9, steady = std::max(1e-3, double(t_end - warm) / 1e9);
    char head[640];
    std::snprintf(head, sizeof head,
                  "{\"streams\":%d,\"subs_per_stream\":%d,\"publishers_up\":%llu,\"subscribers_up\":%llu,"
                  "\"secs\":%.1f,\"fps\":%.2f,\"frames_sent\":%llu,\"frames_received\":%llu,"
                  "\"steady_fps_sent\":%.1f,\"steady_fps_received\":%.1f,"
                  "\"publisher_drops\":%llu,\"seq_gaps\":%llu,\"discontinuities\":%llu,",
                  nstreams, kper, (unsigned long long)pub_up, (unsigned long long)sub_up, dur, fps,
                  (unsigned long long)tx_total, (unsigned long long)rx_total, double(tx_warm) / steady,
                  double(rx_warm) / steady, (unsigned long long)drop_total,
                  (unsigned long long)gaps, (unsigned long long)disconts);
    const std::string out = std::string(head) + "\"e2e_ms\":" + to_json(all) +
                            ",\"worst_second_ms\":" + to_json(worst_sec) + "}\n";
    if (!json_path.empty()) {
        if (FILE* f = std::fopen(json_path.c_str(), "w")) std::fputs(out.c_str(), f), std::fclose(f);
    } else {
        std::fputs(out.c_str(), stderr);
    }
    for (auto& p : pubs) close_peer(*p, nullptr);
    for (auto& s : subs) close_peer(*s, nullptr);
    return pub_up == size_t(nstreams) ? 0 : 1;
}
