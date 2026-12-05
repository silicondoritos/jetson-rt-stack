// =============================================================================
// jrt/webrtc_hub.hpp   every WebRTC viewer of a relay, behind one UDP port
// =============================================================================
// The relay's loop owns one Hub. All viewers share one UDP socket: a datagram
// is STUN, DTLS or SRTP by its first byte (RFC 7983), and belongs to the
// session whose ICE username it carries (STUN) or whose address it comes from
// (everything after the first authenticated STUN check).
//
// Per viewer: ICE-lite credentials, a DTLS handshake, SRTP keys, an RTP
// packetizer, and the last `history` packets as sent, so a NACK is answered
// from memory. Like every other viewer of the relay it starts at an IDR and
// falls back to "wait for the next IDR" when the browser reports it cannot
// decode (PLI), so one viewer on a bad link costs the others nothing.
//
// Single-threaded: every method is called from the relay's loop.
// =============================================================================
#pragma once
#include <sys/socket.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jrt/net.hpp"
#include "jrt/webrtc.hpp"
#include "jrt/webrtc_crypto.hpp"

namespace jrt::rtc {

class Hub {
   public:
    struct Options {
        net::HostPort udp{"", 8189};
        std::string advertise_ip;    // candidate address; "" = the address the WHEP request arrived on
        size_t history = 1024;       // packets kept per viewer for retransmission
        double idle_timeout_s = 20;  // no authenticated STUN for this long: the viewer is gone
        double drop_pct = 0;         // test knob: lose this share of first transmissions on purpose
        int max_sessions = 256;
    };
    struct Created {
        std::string id, answer;
    };

    Hub();
    ~Hub();
    bool open(const Options& o, std::string& err);  // false: unavailable (no OpenSSL) or the bind failed
    bool enabled() const { return fd_ >= 0; }
    int fd() const { return fd_; }
    uint16_t port() const { return port_; }

    // WHEP: an SDP offer for `stream` in, the session and its SDP answer out.
    std::optional<Created> create(const std::string& stream, std::string_view offer, const std::string& local_ip,
                                  int profile_idc, int64_t now, std::string& err);
    bool remove(const std::string& id, const char* why = "closed by the viewer");

    void on_readable(int64_t now);
    // RTP timestamps start at (capture wall clock in ms * 90) mod 2^32 and then follow the publisher's
    // capture clock, so a viewer recovers each frame's capture time from the timestamp alone (it wraps
    // every 13 h) instead of trusting the browser's estimate from sender reports.
    void on_video(const std::string& stream, const uint8_t* au, size_t n, bool key, int64_t src_ns,
                  int64_t capture_wall_ms);
    void timers(int64_t now);

    size_t sessions() const { return sessions_.size(); }
    size_t viewers(const std::string& stream) const;
    std::string stats_json() const;

   private:
    struct Session;
    void on_stun(const uint8_t* p, size_t n, const sockaddr_storage& from, socklen_t flen, int64_t now);
    void on_dtls(Session& s, const uint8_t* p, size_t n, int64_t now);
    void on_rtcp(Session& s, const uint8_t* p, size_t n);
    void send(Session& s, const uint8_t* p, size_t n);
    void send_all(Session& s, std::vector<Bytes>& dgrams);
    Session* by_addr(const sockaddr_storage& a, socklen_t len);
    void erase(const std::string& id, const std::string& why);

    Options opt_;
    int fd_ = -1;
    uint16_t port_ = 0;
    std::unique_ptr<DtlsContext> dtls_;
    std::unordered_map<std::string, std::unique_ptr<Session>> sessions_;  // by id
    std::unordered_map<std::string, Session*> by_ufrag_, by_addr_;
    std::unordered_map<std::string, std::vector<Session*>> by_stream_;
    uint64_t rng_ = 0x9E3779B97F4A7C15ull;
    uint64_t total_sessions_ = 0, bad_stun_ = 0, stray_ = 0;
};

}  // namespace jrt::rtc
