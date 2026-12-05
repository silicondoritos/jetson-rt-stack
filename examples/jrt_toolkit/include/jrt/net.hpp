// =============================================================================
// jrt/net.hpp   thin POSIX socket helpers (TCP/UDP, nonblocking, IPv4/IPv6)
// =============================================================================
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace jrt::net {

struct HostPort {
    std::string host;  // "" or "*" = any address
    uint16_t port = 0;
};

// "host:port", ":port", "[v6]:port", or "host" (default_port). nullopt if bad.
std::optional<HostPort> parse_hostport(std::string_view s, uint16_t default_port = 0);
std::string to_string(const HostPort& hp);

int listen_tcp(const HostPort& hp, std::string& err);         // nonblocking listener
// rcvbuf > 0 sets SO_RCVBUF before connect (it must precede the handshake to bound the window).
int connect_tcp(const HostPort& hp, std::string& err, int rcvbuf = 0);  // nonblocking connect in progress
int bind_udp(const HostPort& hp, int rcvbuf, std::string& err);  // nonblocking datagram socket
int udp_connect(const HostPort& hp, std::string& err);        // nonblocking, connected UDP sender

bool set_nonblock(int fd);
void set_nodelay(int fd);
// Bufferbloat guard for live media: cap UNSENT bytes in the kernel send
// buffer (Linux TCP_NOTSENT_LOWAT). write() then returns EAGAIN once the
// backlog reaches `bytes`, so a slow link backs up into the application queue,
// where the drop-to-IDR policy can act, instead of hiding seconds of stale
// video in the socket. In-flight data (bandwidth x RTT) is not limited, so
// throughput on long fat links is unaffected. Returns false if unsupported.
bool set_notsent_lowat(int fd, int bytes);
std::string peer_name(int fd);

}  // namespace jrt::net
