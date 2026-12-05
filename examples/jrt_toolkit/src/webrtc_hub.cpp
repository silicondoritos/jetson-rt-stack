#include "jrt/webrtc_hub.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <random>

#include "jrt/app.hpp"
#include "jrt/bytes.hpp"
#include "jrt/clock.hpp"

namespace jrt::rtc {
namespace {

std::string addr_key(const sockaddr_storage& a, socklen_t len) {
    return std::string(reinterpret_cast<const char*>(&a), std::min<size_t>(len, sizeof a));
}

std::string addr_text(const sockaddr_storage& a) {
    char ip[INET6_ADDRSTRLEN] = "?";
    uint16_t port = 0;
    if (a.ss_family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(&a);
        inet_ntop(AF_INET, &v4->sin_addr, ip, sizeof ip);
        port = ntohs(v4->sin_port);
    } else if (a.ss_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&a);
        inet_ntop(AF_INET6, &v6->sin6_addr, ip, sizeof ip);
        port = ntohs(v6->sin6_port);
    }
    return std::string(ip) + ":" + std::to_string(port);
}

}  // namespace

struct Hub::Session {
    std::string id, stream, ufrag, pwd;
    sdp::Offer offer;
    sockaddr_storage addr{};
    socklen_t alen = 0;
    std::unique_ptr<DtlsSession> dtls;
    std::unique_ptr<Srtp> tx, rx;
    Packetizer pk;
    uint32_t ssrc;
    bool need_key = true, announced = false;
    // RTP time: 90 kHz from the publisher's capture clock, starting at (capture wall clock ms * 90) mod 2^32
    bool ts_init = false;
    int64_t src0 = 0;
    uint32_t ts0 = 0, last_ts = 0;
    int64_t last_wall_ms = 0;
    // what was sent, as sent (already protected), for NACK
    std::vector<Bytes> hist;
    std::vector<int32_t> hist_seq;
    int64_t created = 0, last_stun = 0, next_sr = 0, next_dtls_timer = 0;
    uint64_t packets = 0, bytes = 0, nacked = 0, retransmitted = 0, not_in_history = 0, plis = 0, send_drops = 0,
             impaired = 0, frames = 0, skipped_frames = 0;
    uint8_t fraction_lost = 0;
    uint32_t jitter = 0;

    Session(uint32_t ssrc_, uint8_t pt, int ext_id, size_t history)
        : pk(ssrc_, pt, ext_id), ssrc(ssrc_), hist(history), hist_seq(history, -1) {}
};

Hub::Hub() = default;
Hub::~Hub() {
    if (fd_ >= 0) close(fd_);
}

bool Hub::open(const Options& o, std::string& err) {
    opt_ = o;
    if (!crypto_available()) {
        err = "built without OpenSSL";
        return false;
    }
    dtls_ = DtlsContext::create(err);
    if (!dtls_) return false;
    fd_ = net::bind_udp(o.udp, 4 << 20, err);
    if (fd_ < 0) return false;
    int snd = 4 << 20;
    setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
    sockaddr_storage ss{};
    socklen_t len = sizeof ss;
    getsockname(fd_, reinterpret_cast<sockaddr*>(&ss), &len);
    port_ = ss.ss_family == AF_INET6 ? ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port)
                                     : ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
    std::random_device rd;
    rng_ ^= (uint64_t(rd()) << 32) | rd();
    return true;
}

size_t Hub::viewers(const std::string& stream) const {
    auto it = by_stream_.find(stream);
    return it == by_stream_.end() ? 0 : it->second.size();
}

std::optional<Hub::Created> Hub::create(const std::string& stream, std::string_view offer, const std::string& local_ip,
                                        int profile_idc, int64_t now, std::string& err) {
    if (!enabled()) {
        err = "WebRTC is off";
        return std::nullopt;
    }
    if (int(sessions_.size()) >= opt_.max_sessions) {
        err = "too many WebRTC viewers";
        return std::nullopt;
    }
    auto o = sdp::parse_offer(offer, profile_idc);
    if (!o) {
        err = "the offer has no H.264 video (packetization-mode=1) with ICE credentials and a fingerprint";
        return std::nullopt;
    }
    std::random_device rd;
    auto s = std::make_unique<Session>(uint32_t(rd()) | 1u, uint8_t(o->pt), o->playout_delay_id, opt_.history);
    s->id = random_token(16);
    s->stream = stream;
    s->ufrag = random_token(8);
    s->pwd = random_token(24);
    s->offer = *o;
    s->created = now;
    sdp::Local l;
    l.ufrag = s->ufrag;
    l.pwd = s->pwd;
    l.fingerprint = dtls_->fingerprint();
    l.ip = opt_.advertise_ip.empty() ? local_ip : opt_.advertise_ip;
    l.port = port_;
    l.ssrc = s->ssrc;
    Created c{s->id, sdp::answer(*o, l)};
    by_ufrag_[s->ufrag] = s.get();
    by_stream_[stream].push_back(s.get());
    sessions_[s->id] = std::move(s);
    ++total_sessions_;
    return c;
}

void Hub::erase(const std::string& id, const std::string& why) {
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    Session& s = *it->second;
    app::log("webrtc viewer %s left %s (%s): %llu packets, %llu retransmitted of %llu asked, %llu PLI",
             s.alen ? addr_text(s.addr).c_str() : "(never connected)", s.stream.c_str(), why.c_str(),
             (unsigned long long)s.packets, (unsigned long long)s.retransmitted, (unsigned long long)s.nacked,
             (unsigned long long)s.plis);
    by_ufrag_.erase(s.ufrag);
    if (s.alen) by_addr_.erase(addr_key(s.addr, s.alen));
    auto& v = by_stream_[s.stream];
    std::erase(v, &s);
    if (v.empty()) by_stream_.erase(s.stream);
    sessions_.erase(it);
}

bool Hub::remove(const std::string& id, const char* why) {
    if (!sessions_.count(id)) return false;
    erase(id, why);
    return true;
}

Hub::Session* Hub::by_addr(const sockaddr_storage& a, socklen_t len) {
    auto it = by_addr_.find(addr_key(a, len));
    return it == by_addr_.end() ? nullptr : it->second;
}

void Hub::send(Session& s, const uint8_t* p, size_t n) {
    if (!s.alen) return;
    if (sendto(fd_, p, n, 0, reinterpret_cast<const sockaddr*>(&s.addr), s.alen) < 0) ++s.send_drops;
}

void Hub::send_all(Session& s, std::vector<Bytes>& dgrams) {
    for (const auto& d : dgrams) send(s, d.data(), d.size());
    dgrams.clear();
}

void Hub::on_readable(int64_t now) {
    uint8_t buf[2048];
    for (int k = 0; k < 256; ++k) {
        sockaddr_storage from{};
        socklen_t flen = sizeof from;
        const ssize_t n = recvfrom(fd_, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &flen);
        if (n <= 0) return;
        switch (classify(buf, size_t(n))) {
            case Demux::Stun: on_stun(buf, size_t(n), from, flen, now); break;
            case Demux::Dtls:
                if (Session* s = by_addr(from, flen)) {
                    const std::string id = s->id;  // on_dtls may erase the session
                    on_dtls(*s, buf, size_t(n), now);
                    (void)id;
                } else {
                    ++stray_;
                }
                break;
            case Demux::Rtp:
                if (Session* s = by_addr(from, flen); s && s->rx && buf[1] >= 192 && buf[1] <= 223)
                    on_rtcp(*s, buf, size_t(n));
                break;
            case Demux::Unknown: ++stray_; break;
        }
    }
}

void Hub::on_stun(const uint8_t* p, size_t n, const sockaddr_storage& from, socklen_t flen, int64_t now) {
    const auto req = stun::parse_binding_request(p, n);
    if (!req) return;
    auto it = by_ufrag_.find(req->username.substr(0, req->username.find(':')));
    if (it == by_ufrag_.end() || !stun::integrity_ok(p, n, *req, it->second->pwd)) {
        ++bad_stun_;
        return;
    }
    Session& s = *it->second;
    const std::string key = addr_key(from, flen);
    if (!s.alen || addr_key(s.addr, s.alen) != key) {  // first check, or the viewer's address changed (NAT rebinding)
        if (s.alen) by_addr_.erase(addr_key(s.addr, s.alen));
        s.addr = from;
        s.alen = flen;
        by_addr_[key] = &s;
    }
    s.last_stun = now;
    const Bytes resp = stun::binding_response(*req, reinterpret_cast<const sockaddr*>(&from), s.pwd);
    send(s, resp.data(), resp.size());
}

void Hub::on_dtls(Session& s, const uint8_t* p, size_t n, int64_t now) {
    if (!s.dtls) {
        s.dtls = std::make_unique<DtlsSession>(*dtls_);
        s.next_dtls_timer = now + 100'000'000;
    }
    std::vector<Bytes> out;
    s.dtls->feed(p, n, out);
    send_all(s, out);
    if (s.dtls->state() == DtlsSession::State::Failed) return erase(s.id, s.dtls->error());
    if (s.dtls->state() != DtlsSession::State::Ready || s.tx) return;
    // The certificate the peer just proved it holds must be the one its SDP offer named.
    if (s.dtls->peer_fingerprint() != s.offer.fingerprint) return erase(s.id, "DTLS certificate does not match the offer");
    std::array<uint8_t, 30> client{}, server{};
    if (!s.dtls->export_keys(client, server)) return erase(s.id, "no SRTP keys from DTLS");
    s.tx = std::make_unique<Srtp>(std::span<const uint8_t>(server.data(), 16), std::span<const uint8_t>(server.data() + 16, 14));
    s.rx = std::make_unique<Srtp>(std::span<const uint8_t>(client.data(), 16), std::span<const uint8_t>(client.data() + 16, 14));
    s.next_sr = now;
    app::log("webrtc viewer %s joined %s: DTLS-SRTP up %.0f ms after the offer, payload type %d%s",
             addr_text(s.addr).c_str(), s.stream.c_str(), double(now - s.created) / 1e6, s.offer.pt,
             s.offer.playout_delay_id ? ", playout-delay 0" : "");
}

void Hub::on_rtcp(Session& s, const uint8_t* p, size_t n) {
    Bytes pkt(p, p + n);
    if (!s.rx->unprotect_rtcp(pkt)) return;
    const rtcp::Feedback f = rtcp::parse(pkt.data(), pkt.size());
    for (uint16_t seq : f.nacks) {
        ++s.nacked;
        const size_t slot = seq % s.hist.size();
        if (s.hist_seq[slot] != int32_t(seq)) {
            ++s.not_in_history;
            continue;
        }
        send(s, s.hist[slot].data(), s.hist[slot].size());
        ++s.retransmitted;
    }
    if (f.keyframe) {
        ++s.plis;
        s.need_key = true;  // nothing sent before the next IDR could be decoded anyway
    }
    if (f.has_rr) {
        s.fraction_lost = f.fraction_lost;
        s.jitter = f.jitter;
    }
}

void Hub::on_video(const std::string& stream, const uint8_t* au, size_t n, bool key, int64_t src_ns,
                   int64_t capture_wall_ms) {
    auto it = by_stream_.find(stream);
    if (it == by_stream_.end()) return;
    for (Session* sp : it->second) {
        Session& s = *sp;
        if (!s.tx) continue;
        if (s.need_key && !key) {
            ++s.skipped_frames;
            continue;
        }
        s.need_key = false;
        if (!s.ts_init) {
            s.ts_init = true;
            s.src0 = src_ns;
            s.ts0 = uint32_t(uint64_t(capture_wall_ms) * 90);  // see the header: the viewer reads capture time from it
        }
        s.last_ts = s.ts0 + uint32_t(uint64_t(src_ns - s.src0) * 9 / 100000);
        s.last_wall_ms = capture_wall_ms;
        ++s.frames;
        for (RtpOut& pkt : s.pk.packetize(au, n, s.last_ts)) {
            if (!s.tx->protect_rtp(pkt.data)) continue;
            const size_t slot = pkt.seq % s.hist.size();
            bool lose = false;
            if (opt_.drop_pct > 0) {  // xorshift: reproducible, and no syscall per packet
                rng_ ^= rng_ << 13;
                rng_ ^= rng_ >> 7;
                rng_ ^= rng_ << 17;
                lose = double(rng_ % 100000) < opt_.drop_pct * 1000.0;
            }
            if (lose) ++s.impaired;
            else send(s, pkt.data.data(), pkt.data.size());
            ++s.packets;
            s.bytes += pkt.data.size();
            s.hist_seq[slot] = pkt.seq;
            s.hist[slot] = std::move(pkt.data);
        }
    }
}

void Hub::timers(int64_t now) {
    std::vector<std::pair<std::string, std::string>> gone;
    for (auto& [id, sp] : sessions_) {
        Session& s = *sp;
        const int64_t quiet = now - (s.last_stun ? s.last_stun : s.created);
        if (quiet > int64_t(opt_.idle_timeout_s * 1e9)) {
            gone.emplace_back(id, s.last_stun ? "no connectivity checks: timed out" : "never connected");
            continue;
        }
        if (s.dtls && s.dtls->state() == DtlsSession::State::Handshaking && now >= s.next_dtls_timer) {
            s.next_dtls_timer = now + 100'000'000;
            std::vector<Bytes> out;
            s.dtls->on_timer(out);
            send_all(s, out);
            if (s.dtls->state() == DtlsSession::State::Failed) gone.emplace_back(id, s.dtls->error());
        }
        if (s.tx && s.ts_init && now >= s.next_sr) {
            s.next_sr = now + 1'000'000'000;
            Bytes sr = rtcp::sender_report(s.ssrc, rtcp::ntp_from_unix_ms(s.last_wall_ms), s.last_ts, s.pk.packets(),
                                           s.pk.octets(), "jrt");
            if (s.tx->protect_rtcp(sr)) send(s, sr.data(), sr.size());
        }
    }
    for (const auto& [id, why] : gone) erase(id, why);
}

std::string Hub::stats_json() const {
    std::string out = "{\"enabled\":" + std::string(enabled() ? "true" : "false") + ",\"port\":" + std::to_string(port_) +
                      ",\"total_sessions\":" + std::to_string(total_sessions_) + ",\"bad_stun\":" +
                      std::to_string(bad_stun_) + ",\"sessions\":[";
    bool first = true;
    char buf[640];
    for (const auto& [id, sp] : sessions_) {
        const Session& s = *sp;
        std::snprintf(buf, sizeof buf,
                      "%s{\"stream\":\"%s\",\"connected\":%s,\"frames\":%llu,\"skipped_frames\":%llu,\"packets\":%llu,"
                      "\"mb\":%.2f,\"nacked\":%llu,\"retransmitted\":%llu,\"not_in_history\":%llu,\"pli\":%llu,"
                      "\"send_drops\":%llu,\"impaired\":%llu,\"fraction_lost\":%.4f,\"jitter_ms\":%.2f}",
                      first ? "" : ",", s.stream.c_str(), s.tx ? "true" : "false", (unsigned long long)s.frames,
                      (unsigned long long)s.skipped_frames, (unsigned long long)s.packets, double(s.bytes) / 1e6,
                      (unsigned long long)s.nacked, (unsigned long long)s.retransmitted,
                      (unsigned long long)s.not_in_history, (unsigned long long)s.plis,
                      (unsigned long long)s.send_drops, (unsigned long long)s.impaired, double(s.fraction_lost) / 256.0,
                      double(s.jitter) / 90.0);
        out += buf;
        first = false;
    }
    return out + "]}";
}

}  // namespace jrt::rtc
