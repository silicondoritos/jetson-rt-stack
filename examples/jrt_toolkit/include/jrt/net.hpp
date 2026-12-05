// =============================================================================
// jrt/net.hpp   thin POSIX socket helpers (TCP/UDP, nonblocking, IPv4/IPv6)
// =============================================================================
#pragma once
#include <sys/socket.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jrt::net {

struct HostPort {
    std::string host;  // "" or "*" = any address
    uint16_t port = 0;
};

// "host:port", ":port", "[v6]:port", or "host" (default_port). nullopt if bad.
std::optional<HostPort> parse_hostport(std::string_view s, uint16_t default_port = 0);
std::string to_string(const HostPort& hp);

struct Addr {
    sockaddr_storage ss{};
    socklen_t len = 0;
    int family = 0;
};
// Every address the name resolves to, in resolver order (for clients that
// rotate through them on failure).
std::vector<Addr> resolve_tcp(const HostPort& hp, std::string& err);

int listen_tcp(const HostPort& hp, std::string& err);  // nonblocking listener
int accept_nb(int listen_fd);                         // nonblocking + close-on-exec, or -1
int socket_cloexec(int family, int type, int protocol);
// Nonblocking connect to one address, still in progress on return (poll for
// POLLOUT, then check SO_ERROR). rcvbuf > 0 sets SO_RCVBUF before connect (it
// must precede the handshake to bound the window).
int connect_addr(const Addr& a, std::string& err, int rcvbuf = 0);
// Connected socket to the first resolved address that answers within
// timeout_ms each, or -1. Nonblocking on return.
int connect_tcp_wait(const HostPort& hp, std::string& err, int rcvbuf = 0, int timeout_ms = 3000);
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
