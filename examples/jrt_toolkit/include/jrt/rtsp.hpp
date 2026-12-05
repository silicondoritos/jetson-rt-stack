// =============================================================================
// jrt/rtsp.hpp   RTSP 1.0 client (RFC 2326) for pulling H.264 from IP cameras
// =============================================================================
// DESCRIBE a camera, SETUP its H.264 track, PLAY, and keep the session alive.
// The client does no I/O itself: the caller owns the TCP socket, feeds in what
// it reads and writes out `take_output()`. That way the protocol is tested from
// byte strings and the app keeps its single poll loop.
//
// Transport is RTP interleaved on the RTSP connection (RFC 2326 s10.12): one
// socket, works through NAT and firewalls, and loss shows up as TCP delay
// rather than corrupt pictures. RTP packets come out through a callback and go
// to the same depacketizer as the loopback UDP path (rtp.hpp).
//
// Handled, because cameras do these things:
//   * Digest (MD5, with or without qop=auth) and Basic authentication; the
//     credentials come from the URL and never appear in a request line or log;
//   * Content-Base / relative control URLs, per-track "a=control";
//   * sprop-parameter-sets: SPS/PPS from the SDP for cameras that do not repeat
//     them in-band, so the first IDR is decodable;
//   * keep-alive at half the session timeout (GET_PARAMETER if offered, else
//     OPTIONS), and interleaved data arriving before the PLAY response;
//   * RTCP sender reports: the camera's (NTP time, RTP time) pair, for mapping
//     media time to wall-clock time.
// Not handled: RTP over UDP, RTSP over HTTP, RTSP 2.0, audio tracks (ignored).
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jrt::rtsp {

std::string md5_hex(std::string_view data);
std::vector<uint8_t> base64_decode(std::string_view s);

struct Url {
    std::string host, user, pass;
    uint16_t port = 554;
    std::string request;  // rtsp://host[:port]/path?query, credentials removed
};
// "rtsp://[user[:pass]@]host[:port][/path]". nullopt if it is not that.
std::optional<Url> parse_url(std::string_view s);

struct Response {
    int code = 0;
    std::map<std::string, std::string> headers;  // names lower-cased
    std::string body;
};
// >0: bytes consumed by one complete response (head + Content-Length body);
// 0: need more; -1: malformed.
long parse_response(const uint8_t* p, size_t n, Response& out);

struct VideoTrack {
    int pt = -1;
    uint32_t clock_rate = 90000;
    std::string control;             // absolute URL for SETUP
    std::vector<uint8_t> param_sets;  // Annex-B SPS+PPS from sprop-parameter-sets ("" if absent)
};
// The first H.264 video track of an SDP. `base` resolves relative control URLs
// (Content-Base, else Content-Location, else the request URL).
std::optional<VideoTrack> parse_sdp(std::string_view sdp, std::string_view base);

// Authorization header value for a WWW-Authenticate challenge ("" if the scheme is unknown).
// `nc` is the request count for this nonce (Digest qop=auth).
std::string authorization(std::string_view challenge, std::string_view method, std::string_view uri,
                          std::string_view user, std::string_view pass, uint32_t nc, std::string_view cnonce);

struct SenderReport {
    uint64_t ntp = 0;     // 32.32 fixed point, seconds since 1900
    uint32_t rtp_ts = 0;  // the same instant in the track's RTP clock
    uint32_t ssrc = 0;
};
// First SR in a (possibly compound) RTCP packet.
std::optional<SenderReport> parse_sender_report(const uint8_t* p, size_t n);

class Client {
   public:
    enum class State { Idle, Options, Describe, Setup, Play, Playing, Failed };
    using RtpSink = std::function<void(const uint8_t* p, size_t n)>;

    Client(Url url, RtpSink on_rtp) : url_(std::move(url)), on_rtp_(std::move(on_rtp)) {}

    void start(int64_t now_ns);                       // queue the first request
    void feed(const uint8_t* p, size_t n, int64_t now_ns);
    void tick(int64_t now_ns);                        // keep-alive
    std::string take_output() { return std::move(out_); }
    bool has_output() const { return !out_.empty(); }
    std::string teardown();                           // request to send before closing ("" if no session)

    State state() const { return state_; }
    const std::string& error() const { return error_; }
    const std::optional<VideoTrack>& track() const { return track_; }
    const std::optional<SenderReport>& sender_report() const { return sr_; }
    double session_timeout_s() const { return timeout_s_; }
    uint64_t rtp_packets() const { return rtp_packets_; }

   private:
    void request(std::string_view method, const std::string& uri, std::string_view extra = "");
    void on_response(const Response& r, int64_t now_ns);
    void fail(std::string why);

    Url url_;
    RtpSink on_rtp_;
    State state_ = State::Idle;
    std::string out_, error_, session_, challenge_, base_;
    std::string last_method_, last_uri_, last_extra_;
    std::vector<uint8_t> in_;
    std::optional<VideoTrack> track_;
    std::optional<SenderReport> sr_;
    uint32_t cseq_ = 0, nc_ = 0;
    bool auth_tried_ = false, get_parameter_ = false, keepalive_pending_ = false;
    double timeout_s_ = 60.0;
    int64_t next_keepalive_ = 0;
    uint64_t rtp_packets_ = 0;
};

const char* to_string(Client::State s);

}  // namespace jrt::rtsp
