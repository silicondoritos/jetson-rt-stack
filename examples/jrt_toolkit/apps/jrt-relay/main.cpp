// =============================================================================
// jrt-relay   many cameras in, every delivery format out, bounded latency per viewer
// =============================================================================
// One network thread around one Poller (epoll on Linux, kqueue on macOS).
// Listeners:
//   --ingest  TCP  publishers (jrt-push, jrt-load): JRT1 frames, first an Open
//                  {"stream":"cam1"} (a bare Hello or no greeting = stream "live")
//   --sub     TCP  JRT1 subscribers (jrt-sub, other relays)
//   --http    TCP  everything a browser or player needs, on one port:
//       /                          static viewer (web/)
//       /ws?s=NAME[&fmt=cmaf]      WebSocket: JRT1 frames (WebCodecs) or fMP4 chunks (MSE)
//       /live/NAME/master.m3u8     LL-HLS (parts, preload hints, blocking reload)
//       /live/NAME/index.m3u8
//       /live/NAME/manifest.mpd    DASH (SegmentTimeline), same segments as HLS
//       /rec/NAME/index.m3u8?from=&to=   recorded time range as a VOD playlist
//       POST /whep/NAME            WebRTC (WHEP): SDP offer in, answer out; DELETE the Location to leave
//   --webrtc  UDP  every WebRTC viewer's ICE, DTLS and SRTP on one port (webrtc_hub.hpp)
//       /api/streams  /api/recordings  /time
//
// Per stream: a GOP cache for instant join (JRT1 and fMP4 flavours), the CMAF
// packager behind HLS and DASH, clock sync with the publisher (uplink delay
// is stamped into every frame), and the HTTP requests parked until the next
// part exists. Per viewer: its own drop-to-next-IDR SendQueue, so one slow
// viewer only ever hurts itself.
//
// Threads: this loop is the only thread that touches sockets or stream state.
// Disk I/O runs on the recorder's threads (recorder.hpp): segments go out over
// a lock-free queue, playback reads come back over another one plus a Waker.
//
// Lifetime rule: kill() only marks a connection dead and detaches it from its
// stream's publisher slot; the end-of-iteration sweep removes it from the
// stream's viewer and waiter lists and closes it. No list is ever modified
// while a fan-out loop is walking it.
// =============================================================================
#include <limits.h>
#include <stdlib.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/clocksync.hpp"
#include "jrt/cmaf.hpp"
#include "jrt/crc.hpp"
#include "jrt/fmp4.hpp"
#include "jrt/gop_cache.hpp"
#include "jrt/http.hpp"
#include "jrt/json.hpp"
#include "jrt/net.hpp"
#include "jrt/out.hpp"
#include "jrt/poller.hpp"
#include "jrt/recorder.hpp"
#include "jrt/stats.hpp"
#include "jrt/webrtc_hub.hpp"
#include "jrt/wire.hpp"
#include "jrt/ws.hpp"

using namespace jrt;

namespace {

constexpr int kTagStats = 1, kTagObjects = 2, kTagMeta = 3;
constexpr size_t kMaxHttpHead = 8192;
constexpr size_t kMaxStaticFile = 8u << 20;
constexpr size_t kMaxWsInbound = 4096;
constexpr size_t kMaxSdp = 48 * 1024;
constexpr const char* kDefaultStream = "live";

enum class Kind { IngestListen, SubListen, HttpListen, Waker, Rtc, Ingest, Sub, Http, Ws };

struct Stream;

// A parked HTTP request: an LL-HLS blocking reload, a preload-hinted part, or
// a segment still being written. Re-evaluated whenever its stream publishes a
// part; answered 503 (manifests) or 404 (media) at its deadline.
struct Wait {
    ws::HttpRequest req;
    std::string file;
    int64_t deadline = 0;
};

struct Conn {
    uint64_t id = 0;
    int fd = -1;
    Kind kind = Kind::Sub;
    std::string peer;
    wire::Reader rd{true};
    std::vector<uint8_t> in;  // HTTP head / WebSocket bytes
    SendQueue q;
    bool authed = false, close_after_flush = false, want_out = false, dead = false;
    bool cmaf = false;         // WebSocket viewer in fMP4 (MSE) mode
    bool keep_alive = true;    // HTTP
    Stream* stream = nullptr;  // published, watched, or (HTTP) waited on
    std::optional<Wait> wait;
    uint64_t io_ticket = 0;  // pending recorder read
    bool io_head = false;
    int64_t opened_ns = 0;
    explicit Conn(QueuePolicy p) : q(p) {}
    bool ws() const { return kind == Kind::Ws; }
    bool viewer() const { return kind == Kind::Sub || kind == Kind::Ws; }
};

struct Stream {
    std::string name;
    Conn* pub = nullptr;
    ClockSync sync;
    uint32_t ping_id = 0;
    int64_t next_ping = 0;
    GopCache gop, chunk_gop;  // since the last IDR: JRT1 Annex-B frames / fMP4 chunks
    std::optional<Bytes> meta, objects;
    cmaf::Packager pk;
    // MSE: one fragment per access unit on a contiguous timeline. The viewer
    // appends in 'sequence' mode, so durations only need to be plausible; an
    // EWMA of capture-time deltas keeps them so.
    std::optional<fmp4::VideoConfig> mse_cfg;
    std::shared_ptr<const Bytes> mse_init;
    uint32_t mse_seq = 0;
    uint64_t mse_dts = 0;
    double frame_ns = 33'333'333;
    int64_t last_src_ns = 0;
    std::vector<Conn*> subs;
    std::vector<Conn*> waiters;
    mutable Rate rate;
    Window uplink{512};
    uint64_t frames = 0, keys = 0, uplink_unknown = 0, parts = 0, segments = 0, rec_dropped = 0;
    int64_t idle_since = 0;
    Stream(std::string n, size_t gop_bytes, cmaf::Options o)
        : name(std::move(n)), gop(gop_bytes), chunk_gop(gop_bytes), pk(o) {}
};

struct Config {
    std::string ingest = "0.0.0.0:7000", sub = "0.0.0.0:7001", http = "0.0.0.0:8080";
    std::string web_root, token;
    QueuePolicy viewer_q, ingest_q;
    double ping_every = 1.0, stats_every = 1.0, log_every = 5.0;
    size_t gop_bytes = 8u << 20;
    int max_subs = 256, max_streams = 256;
    int notsent_bytes = 64 * 1024;
    cmaf::Options cmaf;
    rec::Options rec;
    std::string webrtc = "0.0.0.0:8189";  // "off" disables it
    rtc::Hub::Options rtc;
};

std::string exe_dir() {
    char buf[PATH_MAX];
#if defined(__APPLE__)
    uint32_t sz = sizeof buf;
    if (_NSGetExecutablePath(buf, &sz) != 0) return ".";
    char real[PATH_MAX];
    if (!realpath(buf, real)) return ".";
    std::string s(real);
#else
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
    buf[n] = 0;
    std::string s(buf);
#endif
    return s.substr(0, s.rfind('/'));
}

std::string find_web_root() {
    const std::string d = exe_dir();
    for (const std::string& c : {std::string("web"), d + "/../share/jrt/web", d + "/../web", d + "/../../web"}) {
        struct stat st{};
        if (stat((c + "/index.html").c_str(), &st) == 0) {
            char real[PATH_MAX];
            if (realpath(c.c_str(), real)) return real;
        }
    }
    return {};
}

bool consteq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char d = 0;
    for (size_t i = 0; i < a.size(); ++i) d |= static_cast<unsigned char>(a[i] ^ b[i]);
    return d == 0;
}

OutItem shared_item(SharedBytes b) {
    OutItem it;
    it.payload = std::move(b);
    return it;
}

std::string json_str(const json::Value* v, const std::string& def) {
    return v && v->kind == json::Value::Kind::String ? v->str : def;
}

class Relay {
   public:
    explicit Relay(Config c) : cfg_(std::move(c)), rec_(cfg_.rec, &waker_) {}
    bool init();
    void run();

   private:
    void add_listener(const std::string& spec, Kind k, uint16_t def_port);
    void accept_all(Conn& l);
    void on_readable(Conn& c);
    void on_ingest_frame(Conn& c, wire::Frame& f);
    void on_sub_frame(Conn& c, const wire::Frame& f);
    void on_video(Stream& s, wire::Frame& f, int64_t now);
    void mse_chunk(Stream& s, const wire::Header& h, const Bytes& au, int64_t wall, int64_t now);
    void after_packager(Stream& s, const cmaf::PushResult& r);
    void record(Stream& s, uint64_t msn);
    // HTTP
    void on_http(Conn& c);
    bool route(Conn& c, const ws::HttpRequest& req);  // false: no response yet (parked, reading, upgraded)
    bool live_route(Conn& c, const ws::HttpRequest& req, Stream& s, const std::string& file);
    bool rec_route(Conn& c, const ws::HttpRequest& req, const std::string& name, const std::string& file);
    void api(Conn& c, const ws::HttpRequest& req);
    void whep(Conn& c, const ws::HttpRequest& req, const std::string& body);
    void serve_static(Conn& c, const ws::HttpRequest& req);
    void respond(Conn& c, const ws::HttpRequest& req, int code, std::string_view ctype, std::string body,
                 std::string_view cache = "no-store", std::string_view extra = {});
    void respond_parts(Conn& c, const ws::HttpRequest& req, std::string_view ctype,
                       const std::vector<SharedBytes>& parts, std::string_view cache);
    void http_error(Conn& c, int code);
    void park(Conn& c, Stream& s, const ws::HttpRequest& req, const std::string& file, double timeout_s);
    void wake_waiters(Stream& s);
    void on_ws_bytes(Conn& c);
    bool authorized(const ws::HttpRequest& req) const;
    // streams + viewers
    Stream* stream(const std::string& name, bool create);
    void attach_publisher(Conn& c, const std::string& name);
    void subscribe(Conn& c, Stream& s);
    void detach(Conn& c);
    void fanout_control(Stream& s, wire::Type t, const Bytes& payload, int tag);
    void send(Conn& c);
    void kill(Conn& c, const char* why);
    void timers(int64_t now);
    void drain_reads();
    std::string stats_json(const Stream& s, const Conn& c, int64_t now) const;
    std::string streams_json(int64_t now) const;
    int viewer_count() const;
    Conn* conn_by_id(int fd, uint64_t id);

    Config cfg_;
    Poller poll_;
    Waker waker_;
    rec::Recorder rec_;
    rtc::Hub rtc_;
    std::unordered_map<int, std::unique_ptr<Conn>> conns_;
    std::unordered_map<std::string, std::unique_ptr<Stream>> streams_;
    std::unordered_map<uint64_t, std::pair<int, uint64_t>> io_wait_;  // ticket -> (fd, conn id)
    uint64_t next_conn_id_ = 1, next_ticket_ = 1;
    int64_t next_stats_ = 0, next_log_ = 0, next_gc_ = 0;
    uint64_t http_requests_ = 0, http_parked_ = 0, http_timeouts_ = 0;
    mutable Rate http_rate_;
};

// --- setup -------------------------------------------------------------------

bool Relay::init() {
    if (!poll_.ok() || waker_.fd() < 0) return false;
    add_listener(cfg_.ingest, Kind::IngestListen, 7000);
    add_listener(cfg_.sub, Kind::SubListen, 7001);
    if (cfg_.http != "off") add_listener(cfg_.http, Kind::HttpListen, 8080);
    auto w = std::make_unique<Conn>(QueuePolicy{});
    w->fd = waker_.fd();
    w->kind = Kind::Waker;
    poll_.add(w->fd, true, false);
    conns_[w->fd] = std::move(w);
    if (cfg_.webrtc != "off") {
        std::string err;
        const auto hp = net::parse_hostport(cfg_.webrtc, 8189);
        if (!hp) {
            app::log("bad address: %s", cfg_.webrtc.c_str());
            std::exit(2);
        }
        cfg_.rtc.udp = *hp;
        if (rtc_.open(cfg_.rtc, err)) {
            auto r = std::make_unique<Conn>(QueuePolicy{});
            r->fd = rtc_.fd();
            r->kind = Kind::Rtc;
            poll_.add(r->fd, true, false);
            conns_[r->fd] = std::move(r);
            app::log("listening webrtc udp %s (WHEP: POST /whep/NAME)", net::to_string(*hp).c_str());
        } else {
            app::log("webrtc off: %s", err.c_str());
        }
    }
    if (rec_.enabled()) {
        const auto st = rec_.stats();
        app::log("recording to %s: cap %.1f GB, max age %s, %llu segments already on disk", cfg_.rec.root.c_str(),
                 double(cfg_.rec.max_bytes) / 1e9,
                 cfg_.rec.max_age_s > 0 ? (std::to_string(int(cfg_.rec.max_age_s / 3600)) + " h").c_str() : "none",
                 (unsigned long long)st.segments);
    }
    return true;
}

void Relay::add_listener(const std::string& spec, Kind k, uint16_t def_port) {
    auto hp = net::parse_hostport(spec, def_port);
    if (!hp) {
        app::log("bad address: %s", spec.c_str());
        std::exit(2);
    }
    std::string err;
    const int fd = net::listen_tcp(*hp, err);
    if (fd < 0) {
        app::log("%s", err.c_str());
        std::exit(1);
    }
    auto c = std::make_unique<Conn>(QueuePolicy{});
    c->fd = fd;
    c->kind = k;
    poll_.add(fd, true, false);
    const char* what = k == Kind::IngestListen ? "ingest" : k == Kind::SubListen ? "sub" : "http";
    app::log("listening %-6s %s", what, net::to_string(*hp).c_str());
    conns_[fd] = std::move(c);
}

// --- streams -------------------------------------------------------------------

Stream* Relay::stream(const std::string& name, bool create) {
    auto it = streams_.find(name);
    if (it != streams_.end()) return it->second.get();
    if (!create || !http::valid_stream_name(name) || int(streams_.size()) >= cfg_.max_streams) return nullptr;
    auto s = std::make_unique<Stream>(name, cfg_.gop_bytes, cfg_.cmaf);
    s->idle_since = mono_ns();
    Stream* p = s.get();
    streams_[name] = std::move(s);
    return p;
}

int Relay::viewer_count() const {
    int n = 0;
    for (const auto& [name, s] : streams_)
        for (const Conn* c : s->subs) n += !c->dead;
    return n;
}

Conn* Relay::conn_by_id(int fd, uint64_t id) {
    auto it = conns_.find(fd);
    if (it == conns_.end() || it->second->id != id || it->second->dead) return nullptr;
    return it->second.get();
}

void Relay::attach_publisher(Conn& c, const std::string& name) {
    Stream* s = stream(name, true);
    if (!s) return kill(c, "bad or too many stream names");
    if (s->pub && s->pub != &c) kill(*s->pub, "replaced by a newer publisher");
    s->pub = &c;
    c.stream = s;
    c.authed = true;
    s->sync = ClockSync{};
    s->gop.clear();
    s->chunk_gop.clear();
    s->uplink.clear();
    s->next_ping = 0;
    s->last_src_ns = 0;
    app::log("publisher %s -> %s", c.peer.c_str(), name.c_str());
}

void Relay::subscribe(Conn& c, Stream& s) {
    detach(c);  // a subscriber may switch streams with a new Open
    c.stream = &s;
    c.authed = true;
    s.subs.push_back(&c);
    app::log("viewer %s joined %s (%s), %d viewer(s)", c.peer.c_str(), s.name.c_str(),
             c.ws() ? (c.cmaf ? "ws/mse" : "ws") : "tcp", viewer_count());
    if (s.meta) c.q.push_control(control_item(wire::Type::Meta, s.meta->data(), s.meta->size(), c.ws(), kTagMeta));
    const int64_t now = mono_ns();
    for (const auto& e : (c.cmaf ? s.chunk_gop : s.gop).entries()) {
        wire::Header h = e.h;
        h.flags |= wire::flag::Catchup;
        c.q.push_video(frame_item(h, e.payload, c.ws()), now);
    }
    send(c);
}

// Remove `c` from its stream's lists. Only called outside fan-out loops (the sweep, or a re-subscribe).
void Relay::detach(Conn& c) {
    if (!c.stream) return;
    Stream& s = *c.stream;
    std::erase(s.subs, &c);
    std::erase(s.waiters, &c);
    if (s.pub == &c) s.pub = nullptr;
    if (s.subs.empty() && !s.pub) s.idle_since = mono_ns();
    c.stream = nullptr;
}

void Relay::fanout_control(Stream& s, wire::Type t, const Bytes& payload, int tag) {
    for (Conn* c : s.subs) {
        if (c->dead) continue;
        c->q.push_control(control_item(t, payload.data(), payload.size(), c->ws(), tag));
        send(*c);
    }
}

// --- connections -----------------------------------------------------------------

void Relay::kill(Conn& c, const char* why) {
    if (c.dead) return;
    c.dead = true;
    if (c.kind == Kind::Ingest || c.viewer())
        app::log("close %s %s%s%s (%s) sent=%.1f MB dropped=%llu", c.kind == Kind::Ingest ? "publisher" : "viewer",
                 c.peer.c_str(), c.stream ? " " : "", c.stream ? c.stream->name.c_str() : "", why,
                 double(c.q.stats().bytes_sent) / 1e6, (unsigned long long)c.q.stats().video_dropped);
    if (c.kind == Kind::Ingest && c.stream && c.stream->pub == &c) {
        Stream& s = *c.stream;
        s.pub = nullptr;
        s.gop.clear();
        s.chunk_gop.clear();
        s.idle_since = mono_ns();
        after_packager(s, s.pk.end());  // close the open part and segment: playlists and recordings stay whole
    }
}

void Relay::send(Conn& c) {
    if (c.dead) return;
    const FlushResult r = flush(c.fd, c.q);
    if (r == FlushResult::Error) return kill(c, std::strerror(errno));
    const bool want = r == FlushResult::WouldBlock;
    if (r == FlushResult::Drained && c.close_after_flush) return kill(c, "done");
    if (want != c.want_out) {
        c.want_out = want;
        poll_.modify(c.fd, true, c.want_out);
    }
}

void Relay::accept_all(Conn& l) {
    for (;;) {
        const int fd = net::accept_nb(l.fd);
        if (fd < 0) return;
        net::set_nodelay(fd);
        const bool viewer = l.kind != Kind::IngestListen;
        if (viewer && cfg_.notsent_bytes > 0 && !net::set_notsent_lowat(fd, cfg_.notsent_bytes)) {
            static bool warned = false;
            if (!warned) app::log("WARN TCP_NOTSENT_LOWAT unsupported: slow viewers may buffer in the kernel");
            warned = true;
        }
        auto c = std::make_unique<Conn>(viewer ? cfg_.viewer_q : cfg_.ingest_q);
        c->id = next_conn_id_++;
        c->fd = fd;
        c->peer = net::peer_name(fd);
        c->opened_ns = mono_ns();
        c->kind = l.kind == Kind::IngestListen ? Kind::Ingest : l.kind == Kind::SubListen ? Kind::Sub : Kind::Http;
        poll_.add(fd, true, false);
        Conn& ref = *c;
        conns_[fd] = std::move(c);
        // Legacy JRT1 subscriber with no token sends nothing and expects the default stream.
        if (ref.kind == Kind::Sub && cfg_.token.empty()) {
            if (viewer_count() >= cfg_.max_subs) {
                kill(ref, "too many viewers");
                continue;
            }
            if (Stream* s = stream(kDefaultStream, true)) subscribe(ref, *s);
        }
    }
}

// --- publisher side ----------------------------------------------------------------

void Relay::on_ingest_frame(Conn& c, wire::Frame& f) {
    const int64_t now = mono_ns();
    if (!c.stream) {  // greeting
        if (f.h.type == wire::Type::Open) {
            const auto v = json::parse(std::string_view(reinterpret_cast<const char*>(f.payload.data()), f.payload.size()));
            const std::string name = json_str(v ? v->get("stream") : nullptr, kDefaultStream);
            if (!cfg_.token.empty() && !consteq(json_str(v ? v->get("token") : nullptr, ""), cfg_.token))
                return kill(c, "missing or wrong token");
            return attach_publisher(c, name);
        }
        if (f.h.type == wire::Type::Hello) {
            if (!cfg_.token.empty() && !consteq(std::string(f.payload.begin(), f.payload.end()), cfg_.token))
                return kill(c, "missing or wrong token");
            return attach_publisher(c, kDefaultStream);
        }
        if (!cfg_.token.empty()) return kill(c, "missing or wrong token");
        attach_publisher(c, kDefaultStream);  // legacy publisher: no greeting at all
        if (c.dead) return;
    }
    Stream& s = *c.stream;
    if (s.pub != &c) return;  // replaced; ignore stragglers
    switch (f.h.type) {
        case wire::Type::Video: on_video(s, f, now); break;
        case wire::Type::Meta:
            s.meta = f.payload;
            fanout_control(s, wire::Type::Meta, *s.meta, kTagMeta);
            app::log("%s meta: %.*s", s.name.c_str(), int(std::min<size_t>(s.meta->size(), 200)),
                     reinterpret_cast<const char*>(s.meta->data()));
            break;
        case wire::Type::Objects:
            s.objects = f.payload;
            fanout_control(s, wire::Type::Objects, *s.objects, kTagObjects);
            break;
        case wire::Type::Ping: {
            wire::PingPayload pp;
            if (wire::decode_ping(f.payload.data(), f.payload.size(), pp)) {
                c.q.push_control(pong_item(pp, now, false));
                send(c);
            }
            break;
        }
        case wire::Type::Pong: {
            wire::PingPayload pp;
            if (wire::decode_ping(f.payload.data(), f.payload.size(), pp)) s.sync.add(pp.t1, pp.t2, pp.t3, now);
            break;
        }
        default: break;
    }
}

void Relay::on_video(Stream& s, wire::Frame& f, int64_t now) {
    f.h.relay_ns = now;
    int64_t capture_mono = now;  // the capture instant on OUR monotonic clock
    if (s.sync.valid()) {
        capture_mono = s.sync.to_local(f.h.src_ns);
        const int64_t up = now - capture_mono;
        f.h.uplink_us = int32_t(std::clamp<int64_t>(up / 1000, -1'000'000, 60'000'000));
        s.uplink.add(double(up) / 1e6);
    } else {
        f.h.uplink_us = -1;
        ++s.uplink_unknown;
    }
    const bool key = (f.h.flags & wire::flag::Key) != 0;
    ++s.frames;
    if (key) ++s.keys;
    s.rate.add(now, f.payload.size());
    // Capture wall clock, for PROGRAM-DATE-TIME, prft and recording names.
    const int64_t wall = wall_ms() - std::clamp<int64_t>(now - capture_mono, 0, 10'000'000'000) / 1'000'000;

    auto p = std::make_shared<const Bytes>(std::move(f.payload));
    s.gop.on_video(f.h, p);
    for (Conn* c : s.subs) {
        if (c->dead || c->cmaf) continue;
        c->q.push_video(frame_item(f.h, p, c->ws()), now);
        send(*c);
    }
    if (rtc_.enabled()) rtc_.on_video(s.name, p->data(), p->size(), key, f.h.src_ns, wall);
    mse_chunk(s, f.h, *p, wall, now);
    after_packager(s, s.pk.push(p->data(), p->size(), f.h.src_ns, wall, key));
}

void Relay::mse_chunk(Stream& s, const wire::Header& h, const Bytes& au, int64_t wall, int64_t now) {
    const bool key = (h.flags & wire::flag::Key) != 0;
    if (key) {
        auto cfg = fmp4::config_from_annexb(au.data(), au.size());
        if (cfg && (!s.mse_cfg || !(*cfg == *s.mse_cfg))) {
            s.mse_cfg = std::move(cfg);
            s.mse_init = std::make_shared<const Bytes>(fmp4::init_segment(*s.mse_cfg));
        }
    }
    if (!s.mse_init) return;
    if (s.last_src_ns && h.src_ns > s.last_src_ns) {
        const double d = std::clamp(double(h.src_ns - s.last_src_ns), 5e6, 200e6);
        s.frame_ns += 0.1 * (d - s.frame_ns);
    }
    s.last_src_ns = h.src_ns;
    const fmp4::Sample smp{std::make_shared<const fmp4::Bytes>(fmp4::avcc_from_annexb(au.data(), au.size())),
                           uint32_t(std::lround(s.frame_ns * 9e-5)), key};
    fmp4::FragmentInfo fi;
    fi.sequence = ++s.mse_seq;
    fi.base_dts = s.mse_dts;
    fi.capture_wall_ms = wall;
    s.mse_dts += smp.duration;
    const fmp4::Bytes frag = fmp4::fragment(fi, std::span<const fmp4::Sample>(&smp, 1));
    auto chunk = std::make_shared<Bytes>();
    chunk->reserve(frag.size() + (key ? s.mse_init->size() : 0));
    if (key) chunk->insert(chunk->end(), s.mse_init->begin(), s.mse_init->end());  // every IDR is a complete append
    chunk->insert(chunk->end(), frag.begin(), frag.end());
    wire::Header ch = h;
    ch.type = wire::Type::Cmaf;
    ch.len = uint32_t(chunk->size());
    ch.crc = crc32(chunk->data(), chunk->size());
    SharedBytes shared = std::move(chunk);
    s.chunk_gop.on_video(ch, shared);
    for (Conn* c : s.subs) {
        if (c->dead || !c->cmaf) continue;
        c->q.push_video(frame_item(ch, shared, true), now);
        send(*c);
    }
}

void Relay::after_packager(Stream& s, const cmaf::PushResult& r) {
    s.parts += uint64_t(r.parts_closed);
    s.segments += r.segments_closed.size();
    for (uint64_t msn : r.segments_closed) record(s, msn);
    if (r.parts_closed || !r.segments_closed.empty()) wake_waiters(s);
}

void Relay::record(Stream& s, uint64_t msn) {
    if (!rec_.enabled()) return;
    const cmaf::Segment* seg = s.pk.segment(msn);
    if (!seg || !seg->complete) return;
    rec::Job j;
    j.stream = s.name;
    j.init = s.pk.init(seg->init_id);
    j.wall_ms = seg->wall_ms;
    j.dur_ms = uint32_t(std::max<uint64_t>(1, (seg->duration + 45) / 90));
    for (const auto& p : seg->parts) {  // shared, immutable: the writer thread reads the very same bytes
        j.parts.push_back(p.bytes);
        j.bytes += p.bytes->size();
    }
    if (!rec_.submit(std::move(j))) ++s.rec_dropped;
}

// --- subscriber side ---------------------------------------------------------------

void Relay::on_sub_frame(Conn& c, const wire::Frame& f) {
    const int64_t now = mono_ns();
    if (f.h.type == wire::Type::Open || (f.h.type == wire::Type::Hello && !c.authed)) {
        std::string name = kDefaultStream, tok;
        if (f.h.type == wire::Type::Open) {
            const auto v = json::parse(std::string_view(reinterpret_cast<const char*>(f.payload.data()), f.payload.size()));
            name = json_str(v ? v->get("stream") : nullptr, kDefaultStream);
            tok = json_str(v ? v->get("token") : nullptr, "");
        } else {
            tok.assign(f.payload.begin(), f.payload.end());
        }
        if (!cfg_.token.empty() && !consteq(tok, cfg_.token)) return kill(c, "missing or wrong token");
        if (!c.stream && viewer_count() >= cfg_.max_subs) return kill(c, "too many viewers");
        Stream* s = stream(name, true);
        if (!s) return kill(c, "bad or too many stream names");
        return subscribe(c, *s);
    }
    if (!c.authed) return kill(c, "missing or wrong token");
    if (f.h.type == wire::Type::Ping) {
        wire::PingPayload pp;
        if (wire::decode_ping(f.payload.data(), f.payload.size(), pp)) {
            c.q.push_control(pong_item(pp, now, c.ws()));
            send(c);
        }
    }
}

// --- HTTP ------------------------------------------------------------------------------

bool Relay::authorized(const ws::HttpRequest& req) const {
    if (cfg_.token.empty()) return true;
    return consteq(ws::query_param(req.query, "t"), cfg_.token) || consteq(http::cookie(req, "jrt_t"), cfg_.token);
}

void Relay::respond(Conn& c, const ws::HttpRequest& req, int code, std::string_view ctype, std::string body,
                    std::string_view cache, std::string_view extra) {
    http::Head h;
    h.extra = extra;
    h.code = code;
    h.content_type = ctype;
    h.content_length = body.size();
    h.keep_alive = c.keep_alive;
    h.cors = true;
    h.cache = cache;
    std::string out = http::head(h);
    if (req.method != "HEAD") out += body;
    c.q.push_control(raw_item(reinterpret_cast<const uint8_t*>(out.data()), out.size()));
    if (!c.keep_alive) c.close_after_flush = true;
    send(c);
}

void Relay::respond_parts(Conn& c, const ws::HttpRequest& req, std::string_view ctype,
                          const std::vector<SharedBytes>& parts, std::string_view cache) {
    size_t len = 0;
    for (const auto& p : parts) len += p ? p->size() : 0;
    http::Head h;
    h.content_type = ctype;
    h.content_length = len;
    h.keep_alive = c.keep_alive;
    h.cors = true;
    h.cache = cache;
    const std::string head = http::head(h);
    c.q.push_control(raw_item(reinterpret_cast<const uint8_t*>(head.data()), head.size()));
    if (req.method != "HEAD")
        for (const auto& p : parts)  // zero copy: the packager's bytes go straight to writev
            if (p && !p->empty()) c.q.push_control(shared_item(p));
    if (!c.keep_alive) c.close_after_flush = true;
    send(c);
}

void Relay::http_error(Conn& c, int code) {
    ws::HttpRequest req;
    req.method = "GET";
    respond(c, req, code, "text/plain", std::string(http::reason(code)) + "\n");
}

void Relay::park(Conn& c, Stream& s, const ws::HttpRequest& req, const std::string& file, double timeout_s) {
    c.wait = Wait{req, file, mono_ns() + int64_t(timeout_s * 1e9)};
    c.stream = &s;
    s.waiters.push_back(&c);
    ++http_parked_;
}

void Relay::wake_waiters(Stream& s) {
    if (s.waiters.empty()) return;
    std::vector<Conn*> w;
    w.swap(s.waiters);  // live_route may park again: it pushes onto the fresh list
    for (Conn* c : w) {
        if (c->dead || !c->wait) continue;
        Wait wt = std::move(*c->wait);
        c->wait.reset();
        c->stream = nullptr;
        if (live_route(*c, wt.req, s, wt.file)) {
            if (!c->dead && !c->in.empty()) on_http(*c);  // pipelined requests waiting behind this one
        } else if (c->wait) {
            c->wait->deadline = wt.deadline;  // still not there: keep the original deadline
        }
    }
}

void Relay::on_http(Conn& c) {
    while (!c.dead && !c.wait && !c.io_ticket && !c.close_after_flush && c.kind == Kind::Http) {
        ws::HttpRequest req;
        const long used =
            ws::parse_http_request(reinterpret_cast<const char*>(c.in.data()), c.in.size(), kMaxHttpHead, req);
        if (used == 0) return;
        if (used < 0) {
            c.keep_alive = false;
            return http_error(c, 400);
        }
        // WHEP is the one place a request has a body (the SDP offer) or is not a GET.
        const bool whep_path = req.path.rfind("/whep/", 0) == 0;
        std::string body;
        if (whep_path && req.method == "POST") {
            const auto it = req.headers.find("content-length");
            const auto len = it == req.headers.end() ? std::nullopt : http::parse_u64(it->second);
            if (!len || *len > kMaxSdp) {
                c.keep_alive = false;
                return http_error(c, len ? 413 : 400);
            }
            if (c.in.size() < size_t(used) + size_t(*len)) return;  // the rest of the offer is still coming
            body.assign(c.in.begin() + used, c.in.begin() + used + long(*len));
            c.in.erase(c.in.begin(), c.in.begin() + used + long(*len));
        } else {
            c.in.erase(c.in.begin(), c.in.begin() + used);
        }
        ++http_requests_;
        http_rate_.add(mono_ns(), 1);
        c.keep_alive = !http::wants_close(req);
        if (whep_path && (req.method == "POST" || req.method == "DELETE" || req.method == "OPTIONS")) {
            whep(c, req, body);
            continue;
        }
        if (req.method != "GET" && req.method != "HEAD") {
            c.keep_alive = false;
            return http_error(c, 405);
        }
        if (!route(c, req)) return;
    }
}

bool Relay::route(Conn& c, const ws::HttpRequest& req) {
    const std::string& path = req.path;
    if (path == "/ws") {
        auto key = req.headers.find("sec-websocket-key");
        if (!ws::is_websocket_upgrade(req) || key == req.headers.end()) return http_error(c, 400), true;
        if (!authorized(req)) return http_error(c, 403), true;
        if (viewer_count() >= cfg_.max_subs) return http_error(c, 503), true;
        std::string name = ws::query_param(req.query, "s");
        if (name.empty()) name = kDefaultStream;
        Stream* s = stream(name, true);
        if (!s) return http_error(c, 404), true;
        const std::string resp = ws::handshake_response(ws::accept_key(key->second));
        c.q.push_control(raw_item(reinterpret_cast<const uint8_t*>(resp.data()), resp.size()));
        c.kind = Kind::Ws;
        c.cmaf = ws::query_param(req.query, "fmt") == "cmaf";
        subscribe(c, *s);
        if (!c.in.empty()) on_ws_bytes(c);
        return false;  // the connection is a WebSocket now
    }
    if (path == "/time") {  // DASH UTCTiming (urn:mpeg:dash:utc:http-iso:2014)
        respond(c, req, 200, "text/plain", cmaf::iso8601_ms(wall_ms()));
        return true;
    }
    if (path.rfind("/api/", 0) == 0) {
        if (!authorized(req)) return http_error(c, 403), true;
        api(c, req);
        return true;
    }
    const bool live = path.rfind("/live/", 0) == 0, recd = path.rfind("/rec/", 0) == 0;
    if (live || recd) {
        if (!authorized(req)) return http_error(c, 403), true;
        const std::string rest = path.substr(live ? 6 : 5);
        const size_t slash = rest.find('/');
        if (slash == std::string::npos) return http_error(c, 404), true;
        const std::string name = rest.substr(0, slash), file = rest.substr(slash + 1);
        if (!http::valid_stream_name(name) || file.empty() || file.find('/') != std::string::npos)
            return http_error(c, 404), true;
        if (recd) return rec_route(c, req, name, file);
        Stream* s = stream(name, false);
        if (!s) return http_error(c, 404), true;
        return live_route(c, req, *s, file);
    }
    serve_static(c, req);
    return true;
}

bool Relay::live_route(Conn& c, const ws::HttpRequest& req, Stream& s, const std::string& file) {
    const auto o = http::parse_object(file);
    const cmaf::Packager& pk = s.pk;
    const double target = pk.options().segment_target_s;
    switch (o.kind) {
        case http::ObjectName::Master:
            if (!pk.config()) return park(c, s, req, file, 3 * target), false;
            respond(c, req, 200, "application/vnd.apple.mpegurl", pk.hls_master());
            return true;
        case http::ObjectName::Playlist: {
            const std::string msn_s = ws::query_param(req.query, "_HLS_msn");
            if (!msn_s.empty()) {  // blocking playlist reload (RFC 8216bis 6.2.5.2)
                const auto msn = http::parse_u64(msn_s);
                std::optional<size_t> part;
                if (const std::string ps = ws::query_param(req.query, "_HLS_part"); !ps.empty()) {
                    const auto pv = http::parse_u64(ps);
                    if (!pv) return http_error(c, 400), true;
                    part = size_t(*pv);
                }
                if (!msn || (pk.live() && *msn > pk.next_msn() + 2)) return http_error(c, 400), true;
                if (!pk.has(*msn, part)) return park(c, s, req, file, 3 * target), false;
            }
            if (!pk.live()) return park(c, s, req, file, 3 * target), false;
            respond(c, req, 200, "application/vnd.apple.mpegurl", pk.hls_playlist());
            return true;
        }
        case http::ObjectName::Mpd:
            if (!pk.live()) return park(c, s, req, file, 3 * target), false;
            respond(c, req, 200, "application/dash+xml", pk.dash_mpd(wall_ms()));
            return true;
        case http::ObjectName::Init: {
            auto b = pk.init(uint32_t(o.a));
            if (!b) return http_error(c, 404), true;
            respond_parts(c, req, "video/mp4", {b}, "max-age=3600");
            return true;
        }
        case http::ObjectName::Segment: {
            const cmaf::Segment* seg = pk.segment(o.a);
            if (seg && seg->complete) {
                std::vector<SharedBytes> v;
                for (const auto& p : seg->parts) v.push_back(p.bytes);
                respond_parts(c, req, "video/mp4", v, "max-age=60");
                return true;
            }
            if (pk.live() && o.a >= pk.next_msn() && o.a <= pk.next_msn() + 1)  // being written: wait for it
                return park(c, s, req, file, 2 * target + 1), false;
            return http_error(c, 404), true;
        }
        case http::ObjectName::Part: {
            if (const cmaf::Part* p = pk.part(o.a, size_t(o.b))) {
                respond_parts(c, req, "video/mp4", {p->bytes}, "max-age=60");
                return true;
            }
            // The preload-hinted part (or the next one): hold the request until it exists.
            const bool hinted = pk.live() && ((o.a == pk.next_msn() && o.b <= pk.next_part() + 1) ||
                                              (o.a == pk.next_msn() + 1 && o.b == 0));
            if (hinted) return park(c, s, req, file, 2 * target + 1), false;
            return http_error(c, 404), true;
        }
        case http::ObjectName::None: break;
    }
    return http_error(c, 404), true;
}

bool Relay::rec_route(Conn& c, const ws::HttpRequest& req, const std::string& name, const std::string& file) {
    if (!rec_.enabled()) return http_error(c, 404), true;
    if (file == "index.m3u8") {
        // A recorded time range as a VOD playlist (from/to: Unix ms; default: the last 10 minutes).
        const int64_t now = wall_ms();
        const auto to = http::parse_u64(ws::query_param(req.query, "to"));
        const auto from = http::parse_u64(ws::query_param(req.query, "from"));
        const int64_t t1 = to ? int64_t(*to) : now, t0 = from ? int64_t(*from) : t1 - 600'000;
        if (t1 <= t0 || t1 - t0 > 24ll * 3600 * 1000) return http_error(c, 400), true;
        const auto entries = rec_.range(name, t0, t1);
        if (entries.empty()) return http_error(c, 404), true;
        uint32_t maxd = 1;
        for (const auto& e : entries) maxd = std::max(maxd, (e.dur_ms + 999) / 1000);
        std::string p = "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-INDEPENDENT-SEGMENTS\n";
        p += "#EXT-X-TARGETDURATION:" + std::to_string(maxd) + "\n#EXT-X-MEDIA-SEQUENCE:0\n";
        uint32_t init = 0;
        int64_t prev_end = 0;
        char line[160];
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            if (i > 0 && (e.init != init || std::llabs(e.wall_ms - prev_end) > 1500)) p += "#EXT-X-DISCONTINUITY\n";
            if (i == 0 || e.init != init) {
                std::snprintf(line, sizeof line, "#EXT-X-MAP:URI=\"init_%08x.mp4\"\n", e.init);
                p += line;
                init = e.init;
            }
            p += "#EXT-X-PROGRAM-DATE-TIME:" + cmaf::iso8601_ms(e.wall_ms) + "\n";
            std::snprintf(line, sizeof line, "#EXTINF:%.3f,\n", double(e.dur_ms) / 1000.0);
            p += line;
            p += e.file + "\n";
            prev_end = e.wall_ms + int64_t(e.dur_ms);
        }
        p += "#EXT-X-ENDLIST\n";
        respond(c, req, 200, "application/vnd.apple.mpegurl", std::move(p));
        return true;
    }
    // A recorded segment or init: only names the index knows, read off-loop by the I/O pool.
    const auto path = rec_.path_of(name, file);
    if (!path) return http_error(c, 404), true;
    const uint64_t t = next_ticket_++;
    io_wait_[t] = {c.fd, c.id};
    c.io_ticket = t;
    c.io_head = req.method == "HEAD";
    rec_.read_async(t, *path);
    return false;
}

void Relay::api(Conn& c, const ws::HttpRequest& req) {
    const int64_t now = mono_ns();
    if (req.path == "/api/streams") return respond(c, req, 200, "application/json", streams_json(now));
    if (req.path == "/api/webrtc") return respond(c, req, 200, "application/json", rtc_.stats_json());
    if (req.path == "/api/recordings") {
        std::string out = "{\"enabled\":" + std::string(rec_.enabled() ? "true" : "false");
        if (rec_.enabled()) {
            const auto st = rec_.stats();
            char buf[320];
            std::snprintf(buf, sizeof buf,
                          ",\"bytes\":%llu,\"segments\":%llu,\"written\":%llu,\"evicted\":%llu,\"dropped\":%llu,"
                          "\"errors\":%llu,\"last_write_ms\":%.2f,\"max_write_ms\":%.2f",
                          (unsigned long long)st.total_bytes, (unsigned long long)st.segments,
                          (unsigned long long)st.written, (unsigned long long)st.evicted,
                          (unsigned long long)(st.dropped_full + st.dropped_bytes),
                          (unsigned long long)st.write_errors, st.last_write_ms, st.max_write_ms);
            out += buf;
            out += ",\"streams\":{";
            bool first = true;
            for (const std::string& s : rec_.streams()) {
                out += (first ? "" : ",") + json::escape(s) + ":[";
                first = false;
                bool f2 = true;
                for (const auto& sp : rec_.spans(s)) {
                    out += (f2 ? "[" : ",[") + std::to_string(sp.from_ms) + "," + std::to_string(sp.to_ms) + "]";
                    f2 = false;
                }
                out += "]";
            }
            out += "}";
        }
        out += "}";
        return respond(c, req, 200, "application/json", std::move(out));
    }
    http_error(c, 404);
}

// WHEP (WebRTC-HTTP Egress Protocol): POST /whep/NAME with an SDP offer -> 201, the answer, and a
// Location that DELETE ends. No trickle: the answer carries the relay's one candidate.
void Relay::whep(Conn& c, const ws::HttpRequest& req, const std::string& body) {
    static constexpr std::string_view kCors =
        "Access-Control-Allow-Methods: POST, DELETE, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, Authorization\r\nAccess-Control-Expose-Headers: Location\r\n";
    if (req.method == "OPTIONS") return respond(c, req, 204, "text/plain", "", "no-store", kCors);
    const bool bearer = [&] {
        const auto it = req.headers.find("authorization");
        return it != req.headers.end() && it->second.rfind("Bearer ", 0) == 0 && consteq(it->second.substr(7), cfg_.token);
    }();
    if (!authorized(req) && !bearer) return http_error(c, 403);
    if (!rtc_.enabled()) return respond(c, req, 501, "text/plain", "WebRTC is off in this relay (built without OpenSSL, or --webrtc off)\n");
    const std::string rest = req.path.substr(6);
    const size_t slash = rest.find('/');
    const std::string name = rest.substr(0, slash);
    if (!http::valid_stream_name(name)) return http_error(c, 404);
    if (req.method == "DELETE") {
        if (slash == std::string::npos || !rtc_.remove(rest.substr(slash + 1))) return http_error(c, 404);
        return respond(c, req, 200, "text/plain", "");
    }
    if (slash != std::string::npos) return http_error(c, 404);
    Stream* s = stream(name, true);
    if (!s) return http_error(c, 404);
    // The candidate is the address this very request reached us on: the viewer can evidently route to it.
    sockaddr_storage ss{};
    socklen_t len = sizeof ss;
    std::string ip = "127.0.0.1";
    if (getsockname(c.fd, reinterpret_cast<sockaddr*>(&ss), &len) == 0 && ss.ss_family == AF_INET) {
        char buf[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&ss)->sin_addr, buf, sizeof buf)) ip = buf;
    }
    std::string err;
    const auto* cfg = s->pk.config();
    const auto made = rtc_.create(name, body, ip, cfg ? cfg->sps_info.profile_idc : 0, mono_ns(), err);
    if (!made) return respond(c, req, 400, "text/plain", err + "\n");
    const std::string extra = "Location: /whep/" + name + "/" + made->id + "\r\n" + std::string(kCors);
    respond(c, req, 201, "application/sdp", made->answer, "no-store", extra);
}

void Relay::serve_static(Conn& c, const ws::HttpRequest& req) {
    const std::string rel = ws::sanitize_path(req.path);
    if (rel.empty() || cfg_.web_root.empty()) return http_error(c, 404);
    const std::string path = cfg_.web_root + "/" + rel;
    char real[PATH_MAX];
    if (!realpath(path.c_str(), real) || std::string(real).rfind(cfg_.web_root + "/", 0) != 0)
        return http_error(c, 404);
    struct stat st{};
    if (stat(real, &st) != 0 || !S_ISREG(st.st_mode) || size_t(st.st_size) > kMaxStaticFile)
        return http_error(c, 404);
    std::ifstream f(real, std::ios::binary);
    std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    respond(c, req, 200, ws::content_type(rel), std::move(body));
}

void Relay::on_ws_bytes(Conn& c) {
    for (;;) {
        ws::Frame fr;
        size_t used = 0;
        const ws::Parse r = ws::parse_client_frame(c.in.data(), c.in.size(), kMaxWsInbound, fr, used);
        if (r == ws::Parse::NeedMore) return;
        if (r == ws::Parse::Error) return kill(c, "websocket protocol error");
        c.in.erase(c.in.begin(), c.in.begin() + long(used));
        if (fr.opcode == ws::kClose) {
            uint8_t h[2];
            ws::frame_header(ws::kClose, 0, h);
            c.q.push_control(raw_item(h, 2));
            c.close_after_flush = true;
            return send(c);
        }
        if (fr.opcode == ws::kPing) {
            uint8_t h[10];
            const size_t n = ws::frame_header(ws::kPong, fr.payload.size(), h);
            Bytes b(h, h + n);
            b.insert(b.end(), fr.payload.begin(), fr.payload.end());
            c.q.push_control(raw_item(b.data(), b.size()));
            send(c);
            continue;
        }
        if (fr.opcode != ws::kBinary) continue;
        wire::Reader one;
        one.feed(fr.payload.data(), fr.payload.size());
        wire::Frame f;
        if (one.next(f) == wire::Status::Ok) on_sub_frame(c, f);
        if (c.dead) return;
    }
}

void Relay::drain_reads() {
    while (auto r = rec_.poll_read()) {
        auto it = io_wait_.find(r->ticket);
        if (it == io_wait_.end()) continue;
        Conn* c = conn_by_id(it->second.first, it->second.second);
        io_wait_.erase(it);
        if (!c) continue;  // the client left while the disk was busy
        c->io_ticket = 0;
        ws::HttpRequest req;
        req.method = c->io_head ? "HEAD" : "GET";
        if (!r->data) http_error(*c, 404);
        else respond_parts(*c, req, "video/mp4", {r->data}, "max-age=86400");
        if (!c->dead && !c->in.empty()) on_http(*c);
    }
}

void Relay::on_readable(Conn& c) {
    uint8_t buf[64 * 1024];
    for (int rounds = 0; rounds < 16 && !c.dead; ++rounds) {
        const ssize_t n = read(c.fd, buf, sizeof buf);
        if (n == 0) return kill(c, "peer closed");
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (errno == EINTR) continue;
            return kill(c, std::strerror(errno));
        }
        if (c.kind == Kind::Http || c.kind == Kind::Ws) {
            c.in.insert(c.in.end(), buf, buf + n);
            if (c.kind == Kind::Http) {
                if (c.in.size() > kMaxHttpHead + kMaxSdp) return kill(c, "oversized request");
                on_http(c);
            } else {
                on_ws_bytes(c);
            }
            continue;
        }
        c.rd.feed(buf, size_t(n));
        wire::Frame f;
        for (;;) {
            const wire::Status s = c.rd.next(f);
            if (s == wire::Status::NeedMore) break;
            if (s != wire::Status::Ok) return kill(c, wire::to_string(s));
            if (c.kind == Kind::Ingest) on_ingest_frame(c, f);
            else on_sub_frame(c, f);
            if (c.dead) return;
        }
    }
}

// --- stats + timers ---------------------------------------------------------------------

std::string Relay::stats_json(const Stream& s, const Conn& c, int64_t now) const {
    const Summary up = s.uplink.summary();
    char buf[900];
    std::snprintf(buf, sizeof buf,
                  "{\"relay\":\"%s+%s\",\"stream\":%s,\"ingest\":{\"connected\":%s,\"fps\":%.1f,\"kbps\":%.0f,"
                  "\"frames\":%llu,\"keys\":%llu,\"rtt_ms\":%.3f,\"uplink_ms\":%s},"
                  "\"viewers\":%d,\"you\":{\"queued_kb\":%.1f,\"dropped\":%llu,\"congestions\":%llu,"
                  "\"sent_mb\":%.2f}}",
                  JRT_VERSION, JRT_GIT_REV, json::escape(s.name).c_str(), s.pub ? "true" : "false", s.rate.fps(now),
                  s.rate.kbps(now), (unsigned long long)s.frames, (unsigned long long)s.keys,
                  s.sync.valid() ? double(s.sync.rtt_ns()) / 1e6 : -1.0, to_json(up).c_str(), int(s.subs.size()),
                  double(c.q.video_bytes()) / 1024.0, (unsigned long long)c.q.stats().video_dropped,
                  (unsigned long long)c.q.stats().congestion_events, double(c.q.stats().bytes_sent) / 1e6);
    return buf;
}

std::string Relay::streams_json(int64_t now) const {
    std::vector<const Stream*> v;
    for (const auto& [n, s] : streams_) v.push_back(s.get());
    std::sort(v.begin(), v.end(), [](const Stream* a, const Stream* b) { return a->name < b->name; });
    std::string out = "{\"relay\":\"" JRT_VERSION "+" JRT_GIT_REV "\",\"streams\":[";
    char buf[1024];
    for (size_t i = 0; i < v.size(); ++i) {
        const Stream& s = *v[i];
        const auto* cfg = s.pk.config();
        const Summary up = s.uplink.summary();
        std::snprintf(buf, sizeof buf,
                      "%s{\"name\":%s,\"live\":%s,\"codec\":%s,\"width\":%d,\"height\":%d,\"fps\":%.1f,"
                      "\"kbps\":%.0f,\"viewers\":%d,\"waiting_http\":%d,\"uplink_p50_ms\":%.2f,\"frames\":%llu,"
                      "\"parts\":%llu,\"segments\":%llu,\"rec_dropped\":%llu,\"next_msn\":%llu}",
                      i ? "," : "", json::escape(s.name).c_str(), s.pub ? "true" : "false",
                      json::escape(cfg ? cfg->codec : "").c_str(), cfg ? cfg->width : 0, cfg ? cfg->height : 0,
                      s.rate.fps(now), s.rate.kbps(now), int(s.subs.size() + rtc_.viewers(s.name)), int(s.waiters.size()),
                      up.n ? up.p50 : -1.0, (unsigned long long)s.frames, (unsigned long long)s.parts,
                      (unsigned long long)s.segments, (unsigned long long)s.rec_dropped,
                      (unsigned long long)s.pk.next_msn());
        out += buf;
    }
    out += "]}";
    return out;
}

void Relay::timers(int64_t now) {
    if (rtc_.enabled()) rtc_.timers(now);
    for (auto& [name, sp] : streams_) {
        Stream& s = *sp;
        if (s.pub && !s.pub->dead && now >= s.next_ping) {
            s.next_ping = now + int64_t(cfg_.ping_every * 1e9);
            s.pub->q.push_control(ping_item(++s.ping_id, now, false));
            send(*s.pub);
        }
        // Parked requests past their deadline: manifests 503 (the player retries), media 404.
        std::vector<Conn*> expired;
        for (Conn* c : s.waiters)
            if (!c->dead && c->wait && now >= c->wait->deadline) expired.push_back(c);
        for (Conn* c : expired) {
            std::erase(s.waiters, c);
            const auto kind = http::parse_object(c->wait->file).kind;
            c->wait.reset();
            c->stream = nullptr;
            ++http_timeouts_;
            const bool manifest = kind == http::ObjectName::Playlist || kind == http::ObjectName::Master ||
                                  kind == http::ObjectName::Mpd;
            http_error(*c, manifest ? 503 : 404);
            if (!c->dead && !c->in.empty()) on_http(*c);
        }
    }
    if (now >= next_stats_) {
        next_stats_ = now + int64_t(cfg_.stats_every * 1e9);
        for (auto& [name, sp] : streams_)
            for (Conn* c : sp->subs) {
                if (c->dead) continue;
                const std::string js = stats_json(*sp, *c, now);
                c->q.push_control(control_item(wire::Type::Stats, reinterpret_cast<const uint8_t*>(js.data()),
                                               js.size(), c->ws(), kTagStats));
                send(*c);
            }
    }
    if (now >= next_gc_) {  // forget streams nobody has published or watched for a minute
        next_gc_ = now + 5'000'000'000;
        for (auto it = streams_.begin(); it != streams_.end();) {
            const Stream& s = *it->second;
            if (!s.pub && s.subs.empty() && s.waiters.empty() && now - s.idle_since > 60'000'000'000)
                it = streams_.erase(it);
            else
                ++it;
        }
    }
    if (now >= next_log_) {
        next_log_ = now + int64_t(cfg_.log_every * 1e9);
        int live = 0;
        double fps = 0, kbps = 0;
        uint64_t drops = 0;
        for (auto& [name, sp] : streams_) {
            live += sp->pub != nullptr;
            fps += sp->rate.fps(now);
            kbps += sp->rate.kbps(now);
            for (Conn* c : sp->subs) drops += c->q.stats().video_dropped;
        }
        if (streams_.size() <= 3)
            for (auto& [name, sp] : streams_) {
                const Summary up = sp->uplink.summary();
                app::log("%s: %.1f fps %.0f kbps | uplink p50 %.2f p95 %.2f ms | viewers %zu | msn %llu",
                         name.c_str(), sp->rate.fps(now), sp->rate.kbps(now), up.p50, up.p95,
                         sp->subs.size() + rtc_.viewers(name),
                         (unsigned long long)sp->pk.next_msn());
            }
        size_t parked_now = 0;
        for (auto& [name, sp] : streams_) parked_now += sp->waiters.size();
        app::log("streams %zu (%d live) | in %.0f fps %.1f Mbps | viewers %d drops %llu | http %.0f req/s, "
                 "%zu parked (%llu total, %llu timed out)",
                 streams_.size(), live, fps, kbps / 1000.0, viewer_count() + int(rtc_.sessions()), (unsigned long long)drops,
                 http_rate_.fps(now), parked_now, (unsigned long long)http_parked_, (unsigned long long)http_timeouts_);
        if (rec_.enabled()) {
            const auto st = rec_.stats();
            app::log("recorder %.2f GB in %llu segments | write last %.1f max %.1f ms | dropped %llu evicted %llu",
                     double(st.total_bytes) / 1e9, (unsigned long long)st.segments, st.last_write_ms, st.max_write_ms,
                     (unsigned long long)(st.dropped_full + st.dropped_bytes), (unsigned long long)st.evicted);
        }
    }
}

void Relay::run() {
    PollEvent evs[128];
    while (!app::g_stop.load()) {
        const int n = poll_.wait(evs, 20);
        for (int i = 0; i < n; ++i) {
            auto it = conns_.find(evs[i].fd);
            if (it == conns_.end()) continue;
            Conn& c = *it->second;
            if (c.dead) continue;
            switch (c.kind) {
                case Kind::IngestListen:
                case Kind::SubListen:
                case Kind::HttpListen: accept_all(c); continue;
                case Kind::Waker:
                    waker_.drain();
                    drain_reads();
                    continue;
                case Kind::Rtc: rtc_.on_readable(mono_ns()); continue;
                default: break;
            }
            if (evs[i].error && !evs[i].readable) {
                kill(c, "socket error");
                continue;
            }
            if (evs[i].readable) on_readable(c);
            if (!c.dead && evs[i].writable) send(c);
        }
        timers(mono_ns());
        for (auto it = conns_.begin(); it != conns_.end();) {  // the sweep: the only place lists shrink
            Conn& c = *it->second;
            if (!c.dead) {
                ++it;
                continue;
            }
            detach(c);
            poll_.remove(it->first);
            close(it->first);
            it = conns_.erase(it);
        }
    }
    app::log("shutting down");
}

void usage() {
    std::puts(
        "jrt-relay: many live streams in; JRT1, WebSocket, MSE, LL-HLS and DASH out; optional recording\n\n"
        "  --ingest ADDR        publisher listener                 (0.0.0.0:7000)\n"
        "  --sub ADDR           JRT1 TCP subscriber listener       (0.0.0.0:7001)\n"
        "  --http ADDR|off      viewer, WebSocket, HLS, DASH, API  (0.0.0.0:8080)\n"
        "  --web DIR            static viewer root                 (auto: ./web, ../share/...)\n"
        "  --token SECRET       shared secret (Open/Hello, ?t= or cookie jrt_t)\n"
        "  --max-queue-ms N     per-viewer staleness bound          (250)\n"
        "  --max-queue-kb N     per-viewer byte bound               (4096)\n"
        "  --gop-cache-kb N     catch-up GOP cache per stream       (8192)\n"
        "  --notsent-kb N       per-viewer kernel unsent cap, 0=off (64)\n"
        "  --max-subs N         viewer limit, all streams           (256)\n"
        "  --max-streams N      stream limit                        (256)\n"
        "  --part-ms N          LL-HLS part target                  (200)\n"
        "  --segment-ms N       segment target, closes on an IDR    (1000)\n"
        "  --window N           live segments kept per stream       (6)\n"
        "  --webrtc ADDR|off    WebRTC viewers, one UDP port        (0.0.0.0:8189)\n"
        "  --webrtc-ip IP       address offered to viewers          (the one the request came to)\n"
        "  --webrtc-drop PCT    test: lose this share of packets on purpose (0)\n"
        "  --record DIR         record every stream as CMAF segments\n"
        "  --record-gb N        recording cap, all streams          (8)\n"
        "  --record-hours N     maximum age, 0 = none               (0)\n"
        "  --record-fsync       fdatasync every segment\n"
        "  --io-threads N       playback read threads               (2)\n"
        "  --ping-every S / --stats-every S / --log-every S         (1 / 1 / 5)\n"
        "  --cpu N --rt PRIO    pin + SCHED_FIFO (see docs/JRT_TOOLKIT.md)\n");
}

}  // namespace

int main(int argc, char** argv) {
    app::set_tag("relay");
    app::Args a(argc, argv);
    Config c;
    c.ingest = a.str("ingest", c.ingest);
    c.sub = a.str("sub", c.sub);
    c.http = a.str("http", c.http);
    c.web_root = a.str("web", "");
    c.token = a.str("token", "");
    c.viewer_q.max_age_ns = int64_t(a.num("max-queue-ms", 250) * 1e6);
    c.viewer_q.max_bytes = size_t(a.num("max-queue-kb", 4096) * 1024);
    c.ingest_q.max_age_ns = int64_t(2e9);
    c.gop_bytes = size_t(a.num("gop-cache-kb", 8192) * 1024);
    c.max_subs = int(a.integer("max-subs", 256));
    c.max_streams = int(a.integer("max-streams", 256));
    c.notsent_bytes = int(a.num("notsent-kb", 64) * 1024);
    c.cmaf.part_target_s = a.num("part-ms", 200) / 1000.0;
    c.cmaf.segment_target_s = a.num("segment-ms", 1000) / 1000.0;
    c.cmaf.window_segments = int(a.integer("window", 6));
    c.rec.root = a.str("record", "");
    c.rec.max_bytes = uint64_t(a.num("record-gb", 8) * 1e9);
    c.rec.max_age_s = a.num("record-hours", 0) * 3600.0;
    c.rec.fsync = a.flag("record-fsync");
    c.rec.read_threads = int(a.integer("io-threads", 2));
    c.webrtc = a.str("webrtc", c.webrtc);
    c.rtc.advertise_ip = a.str("webrtc-ip", "");
    c.rtc.drop_pct = a.num("webrtc-drop", 0);
    c.ping_every = a.num("ping-every", 1.0);
    c.stats_every = a.num("stats-every", 1.0);
    c.log_every = a.num("log-every", 5.0);
    if (a.help()) {
        usage();
        return 0;
    }
    app::apply_rt(a);
    if (auto u = a.unknown(); !u.empty()) {
        std::fprintf(stderr, "unknown option %s (see --help)\n", u.front().c_str());
        return 2;
    }
    if (c.cmaf.part_target_s < 0.05 || c.cmaf.segment_target_s < c.cmaf.part_target_s) {
        std::fprintf(stderr, "--part-ms must be >= 50 and <= --segment-ms\n");
        return 2;
    }
    if (c.web_root.empty()) c.web_root = find_web_root();
    else {
        char real[PATH_MAX];
        if (realpath(c.web_root.c_str(), real)) c.web_root = real;
    }
    app::install_signal_handlers();
    app::log("jrt %s (%s)", JRT_VERSION, JRT_GIT_REV);
    if (c.http != "off") app::log("viewer root: %s", c.web_root.empty() ? "(not found: API/media only)" : c.web_root.c_str());
    if (c.token.empty()) app::log("no --token: anyone who can reach these ports can publish or view");
    Relay r(c);
    if (!r.init()) return 1;
    r.run();
    return 0;
}
