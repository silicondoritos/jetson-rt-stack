// =============================================================================
// jrt-relay   one live stream in, many viewers out, bounded latency per viewer
// =============================================================================
// Single-threaded epoll loop. Three listeners:
//   --ingest  TCP  the device (jrt-push) connects here and sends JRT1 frames
//   --sub     TCP  JRT1 subscribers (jrt-sub, recorders, other relays)
//   --http    TCP  static viewer (web/) + WebSocket subscribers at /ws
//
// Per viewer the relay keeps its own SendQueue (drop-to-next-IDR), so a slow
// viewer only ever degrades itself. New viewers get the cached GOP flagged
// Catchup for an instant picture. The relay pings the device to estimate the
// device->relay one-way delay (uplink_us) and stamps it, with its own receive
// time, into every frame it forwards; viewers do the same against the relay,
// so latency is attributed per hop. See docs/JRT_TOOLKIT.md.
// =============================================================================
#include <limits.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "jrt/app.hpp"
#include "jrt/clock.hpp"
#include "jrt/clocksync.hpp"
#include "jrt/gop_cache.hpp"
#include "jrt/json.hpp"
#include "jrt/net.hpp"
#include "jrt/out.hpp"
#include "jrt/stats.hpp"
#include "jrt/wire.hpp"
#include "jrt/ws.hpp"

using namespace jrt;

namespace {

constexpr int kTagStats = 1, kTagObjects = 2, kTagMeta = 3;
constexpr size_t kMaxHttpHead = 8192;
constexpr size_t kMaxStaticFile = 8u << 20;
constexpr size_t kMaxWsInbound = 4096;

enum class Kind { IngestListen, SubListen, HttpListen, Ingest, Sub, Http, Ws };

struct Conn {
    int fd = -1;
    Kind kind = Kind::Sub;
    std::string peer;
    wire::Reader rd{true};
    std::vector<uint8_t> in;  // HTTP head / WebSocket bytes
    SendQueue q;
    bool authed = false, subscribed = false, close_after_flush = false, want_out = false, dead = false;
    int64_t opened_ns = 0;
    explicit Conn(QueuePolicy p) : q(p) {}
    bool ws() const { return kind == Kind::Ws; }
};

struct Config {
    std::string ingest = "0.0.0.0:7000", sub = "0.0.0.0:7001", http = "0.0.0.0:8080";
    std::string web_root, token;
    QueuePolicy viewer_q, ingest_q;
    double ping_every = 1.0, stats_every = 1.0, log_every = 5.0;
    size_t gop_bytes = 8u << 20;
    int max_subs = 32;
    int notsent_bytes = 64 * 1024;
};

std::string exe_dir() {
    char buf[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
    buf[n] = 0;
    std::string s(buf);
    return s.substr(0, s.rfind('/'));
}

std::string find_web_root() {
    const std::string d = exe_dir();
    for (const std::string& c : {std::string("web"), d + "/../share/jrt/web", d + "/../web",
                                 d + "/../../web"}) {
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

class Relay {
   public:
    explicit Relay(Config c) : cfg_(std::move(c)), gop_(cfg_.gop_bytes) {}
    bool init();
    void run();

   private:
    void add_listener(const std::string& spec, Kind k, uint16_t def_port);
    void accept_all(Conn& l);
    void on_readable(Conn& c);
    void on_ingest_frame(Conn& c, wire::Frame& f);
    void on_sub_frame(Conn& c, const wire::Frame& f);
    void on_http(Conn& c);
    void on_ws_bytes(Conn& c);
    void serve_static(Conn& c, const std::string& path);
    void http_error(Conn& c, int code, const char* text);
    void promote_ingest(Conn& c);
    void subscribe(Conn& c);
    void fanout_video(const wire::Header& h, const SharedBytes& p, int64_t now);
    void fanout_control(wire::Type t, const Bytes& payload, int tag);
    void send(Conn& c);
    void kill(Conn& c, const char* why);
    void update_events(Conn& c);
    void timers(int64_t now);
    std::string stats_json(const Conn& c, int64_t now);
    int subscriber_count() const;

    Config cfg_;
    int ep_ = -1;
    std::unordered_map<int, std::unique_ptr<Conn>> conns_;
    int ingest_fd_ = -1;
    ClockSync push_sync_;
    GopCache gop_;
    std::optional<Bytes> meta_, objects_;
    uint32_t ping_id_ = 0;
    int64_t next_ping_ = 0, next_stats_ = 0, next_log_ = 0;
    Rate in_rate_;
    Window uplink_win_{512};
    uint64_t in_frames_ = 0, in_keys_ = 0, uplink_unknown_ = 0;
};

bool Relay::init() {
    ep_ = epoll_create1(EPOLL_CLOEXEC);
    if (ep_ < 0) return false;
    add_listener(cfg_.ingest, Kind::IngestListen, 7000);
    add_listener(cfg_.sub, Kind::SubListen, 7001);
    if (cfg_.http != "off") add_listener(cfg_.http, Kind::HttpListen, 8080);
    return !conns_.empty();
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
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    epoll_ctl(ep_, EPOLL_CTL_ADD, fd, &ev);
    const char* what = k == Kind::IngestListen ? "ingest" : k == Kind::SubListen ? "sub" : "http";
    app::log("listening %-6s %s", what, net::to_string(*hp).c_str());
    conns_[fd] = std::move(c);
}

int Relay::subscriber_count() const {
    int n = 0;
    for (const auto& [fd, c] : conns_)
        if (c->subscribed && !c->dead) ++n;
    return n;
}

void Relay::update_events(Conn& c) {
    epoll_event ev{};
    ev.events = EPOLLIN | (c.want_out ? EPOLLOUT : 0u);
    ev.data.fd = c.fd;
    epoll_ctl(ep_, EPOLL_CTL_MOD, c.fd, &ev);
}

void Relay::kill(Conn& c, const char* why) {
    if (c.dead) return;
    c.dead = true;
    if (c.kind == Kind::Ingest || c.kind == Kind::Sub || c.kind == Kind::Ws)
        app::log("close %s %s (%s) sent=%.1f MB dropped=%llu", c.kind == Kind::Ingest ? "ingest" : "viewer",
                 c.peer.c_str(), why, double(c.q.stats().bytes_sent) / 1e6,
                 (unsigned long long)c.q.stats().video_dropped);
    if (c.fd == ingest_fd_) {
        ingest_fd_ = -1;
        gop_.clear();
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
        update_events(c);
    }
}

void Relay::accept_all(Conn& l) {
    for (;;) {
        const int fd = accept4(l.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        net::set_nodelay(fd);
        const bool viewer = l.kind != Kind::IngestListen;
        if (viewer && cfg_.notsent_bytes > 0 && !net::set_notsent_lowat(fd, cfg_.notsent_bytes)) {
            static bool warned = false;
            if (!warned) app::log("WARN TCP_NOTSENT_LOWAT unsupported: slow viewers may buffer in the kernel");
            warned = true;
        }
        if (viewer && subscriber_count() >= cfg_.max_subs && l.kind == Kind::SubListen) {
            close(fd);
            app::log("refused subscriber: --max-subs %d reached", cfg_.max_subs);
            continue;
        }
        auto c = std::make_unique<Conn>(viewer ? cfg_.viewer_q : cfg_.ingest_q);
        c->fd = fd;
        c->peer = net::peer_name(fd);
        c->opened_ns = mono_ns();
        c->kind = l.kind == Kind::IngestListen ? Kind::Ingest
                  : l.kind == Kind::SubListen  ? Kind::Sub
                                               : Kind::Http;
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        epoll_ctl(ep_, EPOLL_CTL_ADD, fd, &ev);
        Conn& ref = *c;
        conns_[fd] = std::move(c);
        if (cfg_.token.empty()) {
            ref.authed = true;
            if (ref.kind == Kind::Ingest) promote_ingest(ref);
            if (ref.kind == Kind::Sub) subscribe(ref);
        }
    }
}

void Relay::promote_ingest(Conn& c) {
    if (ingest_fd_ >= 0 && ingest_fd_ != c.fd) {
        auto it = conns_.find(ingest_fd_);
        if (it != conns_.end()) kill(*it->second, "replaced by a newer ingest");
    }
    ingest_fd_ = c.fd;
    push_sync_ = ClockSync{};
    gop_.clear();
    uplink_win_.clear();
    next_ping_ = 0;
    app::log("ingest connected from %s", c.peer.c_str());
}

void Relay::subscribe(Conn& c) {
    c.subscribed = true;
    app::log("viewer %s joined (%s), %d viewer(s)", c.peer.c_str(), c.ws() ? "ws" : "tcp",
             subscriber_count());
    if (meta_) c.q.push_control(control_item(wire::Type::Meta, meta_->data(), meta_->size(), c.ws(), kTagMeta));
    const int64_t now = mono_ns();
    for (const auto& e : gop_.entries()) {
        wire::Header h = e.h;
        h.flags |= wire::flag::Catchup;
        c.q.push_video(frame_item(h, e.payload, c.ws()), now);
    }
    send(c);
}

void Relay::fanout_video(const wire::Header& h, const SharedBytes& p, int64_t now) {
    for (auto& [fd, c] : conns_) {
        if (!c->subscribed || c->dead) continue;
        c->q.push_video(frame_item(h, p, c->ws()), now);
        send(*c);
    }
}

void Relay::fanout_control(wire::Type t, const Bytes& payload, int tag) {
    for (auto& [fd, c] : conns_) {
        if (!c->subscribed || c->dead) continue;
        c->q.push_control(control_item(t, payload.data(), payload.size(), c->ws(), tag));
        send(*c);
    }
}

void Relay::on_ingest_frame(Conn& c, wire::Frame& f) {
    const int64_t now = mono_ns();
    if (!c.authed) {
        if (f.h.type == wire::Type::Hello &&
            consteq(std::string(f.payload.begin(), f.payload.end()), cfg_.token)) {
            c.authed = true;
            promote_ingest(c);
            return;
        }
        return kill(c, "missing or wrong token");
    }
    if (c.fd != ingest_fd_) return;  // replaced; ignore stragglers
    switch (f.h.type) {
        case wire::Type::Video: {
            f.h.relay_ns = now;
            if (push_sync_.valid()) {
                const int64_t up = now - push_sync_.to_local(f.h.src_ns);
                f.h.uplink_us = int32_t(std::clamp<int64_t>(up / 1000, -1'000'000, 60'000'000));
                uplink_win_.add(double(up) / 1e6);
            } else {
                f.h.uplink_us = -1;
                ++uplink_unknown_;
            }
            ++in_frames_;
            if (f.h.flags & wire::flag::Key) ++in_keys_;
            in_rate_.add(now, f.payload.size());
            auto p = std::make_shared<const Bytes>(std::move(f.payload));
            gop_.on_video(f.h, p);
            fanout_video(f.h, p, now);
            break;
        }
        case wire::Type::Meta:
            meta_ = f.payload;
            fanout_control(wire::Type::Meta, *meta_, kTagMeta);
            app::log("stream meta: %.*s", int(std::min<size_t>(meta_->size(), 200)),
                     reinterpret_cast<const char*>(meta_->data()));
            break;
        case wire::Type::Objects:
            objects_ = f.payload;
            fanout_control(wire::Type::Objects, *objects_, kTagObjects);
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
            if (wire::decode_ping(f.payload.data(), f.payload.size(), pp))
                push_sync_.add(pp.t1, pp.t2, pp.t3, now);
            break;
        }
        default: break;
    }
}

void Relay::on_sub_frame(Conn& c, const wire::Frame& f) {
    const int64_t now = mono_ns();
    if (!c.authed) {
        if (f.h.type == wire::Type::Hello &&
            consteq(std::string(f.payload.begin(), f.payload.end()), cfg_.token)) {
            c.authed = true;
            subscribe(c);
            return;
        }
        return kill(c, "missing or wrong token");
    }
    if (f.h.type == wire::Type::Ping) {
        wire::PingPayload pp;
        if (wire::decode_ping(f.payload.data(), f.payload.size(), pp)) {
            c.q.push_control(pong_item(pp, now, c.ws()));
            send(c);
        }
    }
}

void Relay::http_error(Conn& c, int code, const char* text) {
    char buf[256];
    const int n = std::snprintf(buf, sizeof buf,
                                "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\n"
                                "Connection: close\r\n\r\n%s\n",
                                code, text, std::strlen(text) + 1, text);
    c.q.push_control(raw_item(reinterpret_cast<const uint8_t*>(buf), size_t(n)));
    c.close_after_flush = true;
    send(c);
}

void Relay::serve_static(Conn& c, const std::string& url_path) {
    const std::string rel = ws::sanitize_path(url_path);
    if (rel.empty() || cfg_.web_root.empty()) return http_error(c, 404, "Not Found");
    const std::string path = cfg_.web_root + "/" + rel;
    char real[PATH_MAX];
    if (!realpath(path.c_str(), real) || std::string(real).rfind(cfg_.web_root + "/", 0) != 0)
        return http_error(c, 404, "Not Found");
    struct stat st{};
    if (stat(real, &st) != 0 || !S_ISREG(st.st_mode) || size_t(st.st_size) > kMaxStaticFile)
        return http_error(c, 404, "Not Found");
    std::ifstream f(real, std::ios::binary);
    std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::string head = "HTTP/1.1 200 OK\r\nContent-Type: ";
    head += ws::content_type(rel);
    head += "\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
            "Connection: close\r\n\r\n";
    head += body;
    c.q.push_control(raw_item(reinterpret_cast<const uint8_t*>(head.data()), head.size()));
    c.close_after_flush = true;
    send(c);
}

void Relay::on_http(Conn& c) {
    ws::HttpRequest req;
    const long used = ws::parse_http_request(reinterpret_cast<const char*>(c.in.data()), c.in.size(),
                                             kMaxHttpHead, req);
    if (used == 0) return;
    if (used < 0) return http_error(c, 400, "Bad Request");
    c.in.erase(c.in.begin(), c.in.begin() + used);
    if (req.method != "GET") return http_error(c, 405, "Method Not Allowed");
    if (req.path == "/ws") {
        if (!ws::is_websocket_upgrade(req)) return http_error(c, 400, "Expected WebSocket upgrade");
        if (!cfg_.token.empty() && !consteq(ws::query_param(req.query, "t"), cfg_.token))
            return http_error(c, 403, "Forbidden");
        if (subscriber_count() >= cfg_.max_subs) return http_error(c, 503, "Too many viewers");
        const std::string resp = ws::handshake_response(ws::accept_key(req.headers["sec-websocket-key"]));
        c.q.push_control(raw_item(reinterpret_cast<const uint8_t*>(resp.data()), resp.size()));
        c.kind = Kind::Ws;
        c.authed = true;
        subscribe(c);
        if (!c.in.empty()) on_ws_bytes(c);
        return;
    }
    serve_static(c, req.path);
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
                if (c.in.size() > kMaxHttpHead + 1024) return kill(c, "oversized request");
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

std::string Relay::stats_json(const Conn& c, int64_t now) {
    const Summary up = uplink_win_.summary();
    char buf[768];
    std::snprintf(buf, sizeof buf,
                  "{\"relay\":\"%s+%s\",\"ingest\":{\"connected\":%s,\"fps\":%.1f,\"kbps\":%.0f,"
                  "\"frames\":%llu,\"keys\":%llu,\"rtt_ms\":%.3f,\"uplink_ms\":%s},"
                  "\"viewers\":%d,\"you\":{\"queued_kb\":%.1f,\"dropped\":%llu,\"congestions\":%llu,"
                  "\"sent_mb\":%.2f}}",
                  JRT_VERSION, JRT_GIT_REV, ingest_fd_ >= 0 ? "true" : "false", in_rate_.fps(now),
                  in_rate_.kbps(now), (unsigned long long)in_frames_, (unsigned long long)in_keys_,
                  push_sync_.valid() ? double(push_sync_.rtt_ns()) / 1e6 : -1.0, to_json(up).c_str(),
                  subscriber_count(), double(c.q.video_bytes()) / 1024.0,
                  (unsigned long long)c.q.stats().video_dropped,
                  (unsigned long long)c.q.stats().congestion_events, double(c.q.stats().bytes_sent) / 1e6);
    return buf;
}

void Relay::timers(int64_t now) {
    if (ingest_fd_ >= 0 && now >= next_ping_) {
        next_ping_ = now + int64_t(cfg_.ping_every * 1e9);
        auto it = conns_.find(ingest_fd_);
        if (it != conns_.end()) {
            it->second->q.push_control(ping_item(++ping_id_, now, false));
            send(*it->second);
        }
    }
    if (now >= next_stats_) {
        next_stats_ = now + int64_t(cfg_.stats_every * 1e9);
        for (auto& [fd, c] : conns_) {
            if (!c->subscribed || c->dead) continue;
            const std::string js = stats_json(*c, now);
            c->q.push_control(control_item(wire::Type::Stats, reinterpret_cast<const uint8_t*>(js.data()),
                                           js.size(), c->ws(), kTagStats));
            send(*c);
        }
    }
    if (now >= next_log_) {
        next_log_ = now + int64_t(cfg_.log_every * 1e9);
        const Summary up = uplink_win_.summary();
        uint64_t drops = 0;
        for (const auto& [fd, c] : conns_)
            if (c->subscribed) drops += c->q.stats().video_dropped;
        if (ingest_fd_ >= 0)
            app::log("ingest %.1f fps %.0f kbps | uplink p50 %.2f p95 %.2f ms rtt %.2f ms | viewers %d drops %llu",
                     in_rate_.fps(now), in_rate_.kbps(now), up.p50, up.p95,
                     push_sync_.valid() ? double(push_sync_.rtt_ns()) / 1e6 : -1.0, subscriber_count(),
                     (unsigned long long)drops);
        else
            app::log("waiting for ingest | viewers %d", subscriber_count());
    }
}

void Relay::run() {
    epoll_event evs[64];
    while (!app::g_stop.load()) {
        const int n = epoll_wait(ep_, evs, 64, 20);
        for (int i = 0; i < n; ++i) {
            auto it = conns_.find(evs[i].data.fd);
            if (it == conns_.end()) continue;
            Conn& c = *it->second;
            if (c.dead) continue;
            if (c.kind == Kind::IngestListen || c.kind == Kind::SubListen || c.kind == Kind::HttpListen) {
                accept_all(c);
                continue;
            }
            if (evs[i].events & (EPOLLERR | EPOLLHUP)) {
                if (!(evs[i].events & EPOLLIN)) {
                    kill(c, "socket error");
                    continue;
                }
            }
            if (evs[i].events & EPOLLIN) on_readable(c);
            if (!c.dead && (evs[i].events & EPOLLOUT)) send(c);
        }
        timers(mono_ns());
        for (auto it = conns_.begin(); it != conns_.end();) {
            if (it->second->dead) {
                epoll_ctl(ep_, EPOLL_CTL_DEL, it->first, nullptr);
                close(it->first);
                it = conns_.erase(it);
            } else {
                ++it;
            }
        }
    }
    app::log("shutting down");
}

void usage() {
    std::puts(
        "jrt-relay: one live JRT1 stream in, many viewers out\n\n"
        "  --ingest ADDR        device ingest listener           (0.0.0.0:7000)\n"
        "  --sub ADDR           JRT1 TCP subscriber listener     (0.0.0.0:7001)\n"
        "  --http ADDR|off      viewer page + WebSocket /ws      (0.0.0.0:8080)\n"
        "  --web DIR            static viewer root               (auto: ./web, ../share/...)\n"
        "  --token SECRET       require a shared secret (Hello frame / ?t= on /ws)\n"
        "  --max-queue-ms N     per-viewer staleness bound        (250)\n"
        "  --max-queue-kb N     per-viewer byte bound             (4096)\n"
        "  --gop-cache-kb N     catch-up GOP cache                (8192)\n"
        "  --notsent-kb N       per-viewer kernel unsent cap, 0=off (64)\n"
        "  --max-subs N         viewer limit                      (32)\n"
        "  --ping-every S / --stats-every S / --log-every S       (1 / 1 / 5)\n"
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
    c.max_subs = int(a.integer("max-subs", 32));
    c.notsent_bytes = int(a.num("notsent-kb", 64) * 1024);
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
    if (c.web_root.empty()) c.web_root = find_web_root();
    else {
        char real[PATH_MAX];
        if (realpath(c.web_root.c_str(), real)) c.web_root = real;
    }
    app::install_signal_handlers();
    app::log("jrt %s (%s)", JRT_VERSION, JRT_GIT_REV);
    if (c.http != "off") app::log("viewer root: %s", c.web_root.empty() ? "(not found: /ws only)" : c.web_root.c_str());
    if (c.token.empty()) app::log("no --token: anyone who can reach these ports can publish or view");
    Relay r(c);
    if (!r.init()) return 1;
    r.run();
    return 0;
}
