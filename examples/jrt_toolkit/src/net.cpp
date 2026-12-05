#include "jrt/net.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstring>

namespace jrt::net {
namespace {

struct AddrList {
    addrinfo* ai = nullptr;
    ~AddrList() {
        if (ai) freeaddrinfo(ai);
    }
};

bool resolve(const HostPort& hp, int socktype, bool passive, AddrList& out, std::string& err) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = socktype;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    const std::string port = std::to_string(hp.port);
    const char* host = (hp.host.empty() || hp.host == "*") ? nullptr : hp.host.c_str();
    if (!host && !passive) host = "127.0.0.1";
    const int rc = getaddrinfo(host, port.c_str(), &hints, &out.ai);
    if (rc != 0) {
        err = std::string("resolve ") + to_string(hp) + ": " + gai_strerror(rc);
        return false;
    }
    return true;
}

}  // namespace

std::optional<HostPort> parse_hostport(std::string_view s, uint16_t default_port) {
    HostPort hp;
    std::string_view port;
    if (!s.empty() && s.front() == '[') {
        const size_t rb = s.find(']');
        if (rb == std::string_view::npos) return std::nullopt;
        hp.host = std::string(s.substr(1, rb - 1));
        std::string_view rest = s.substr(rb + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') return std::nullopt;
            port = rest.substr(1);
        }
    } else {
        const size_t c = s.rfind(':');
        if (c != std::string_view::npos && s.find(':') == c) {
            hp.host = std::string(s.substr(0, c));
            port = s.substr(c + 1);
        } else {
            hp.host = std::string(s);
        }
    }
    if (port.empty()) {
        if (default_port == 0) return std::nullopt;
        hp.port = default_port;
        return hp;
    }
    unsigned v = 0;
    auto [ptr, ec] = std::from_chars(port.data(), port.data() + port.size(), v);
    if (ec != std::errc() || ptr != port.data() + port.size() || v == 0 || v > 65535)
        return std::nullopt;
    hp.port = uint16_t(v);
    return hp;
}

std::string to_string(const HostPort& hp) {
    const bool v6 = hp.host.find(':') != std::string::npos;
    return (v6 ? "[" + hp.host + "]" : (hp.host.empty() ? "*" : hp.host)) + ":" +
           std::to_string(hp.port);
}

bool set_nonblock(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

void set_nodelay(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

int listen_tcp(const HostPort& hp, std::string& err) {
    AddrList al;
    if (!resolve(hp, SOCK_STREAM, true, al, err)) return -1;
    for (addrinfo* a = al.ai; a; a = a->ai_next) {
        const int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(fd, a->ai_addr, a->ai_addrlen) == 0 && listen(fd, 64) == 0 && set_nonblock(fd))
            return fd;
        err = "listen " + to_string(hp) + ": " + std::strerror(errno);
        close(fd);
    }
    if (err.empty()) err = "listen " + to_string(hp) + ": no usable address";
    return -1;
}

bool set_notsent_lowat(int fd, int bytes) {
#ifdef TCP_NOTSENT_LOWAT
    return setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &bytes, sizeof bytes) == 0;
#else
    (void)fd;
    (void)bytes;
    return false;
#endif
}

int connect_tcp(const HostPort& hp, std::string& err, int rcvbuf) {
    AddrList al;
    if (!resolve(hp, SOCK_STREAM, false, al, err)) return -1;
    for (addrinfo* a = al.ai; a; a = a->ai_next) {
        const int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        set_nonblock(fd);
        set_nodelay(fd);
        if (rcvbuf > 0) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0 || errno == EINPROGRESS) return fd;
        err = "connect " + to_string(hp) + ": " + std::strerror(errno);
        close(fd);
    }
    if (err.empty()) err = "connect " + to_string(hp) + ": no usable address";
    return -1;
}

int bind_udp(const HostPort& hp, int rcvbuf, std::string& err) {
    AddrList al;
    if (!resolve(hp, SOCK_DGRAM, true, al, err)) return -1;
    for (addrinfo* a = al.ai; a; a = a->ai_next) {
        const int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (rcvbuf > 0) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
        if (bind(fd, a->ai_addr, a->ai_addrlen) == 0 && set_nonblock(fd)) return fd;
        err = "bind udp " + to_string(hp) + ": " + std::strerror(errno);
        close(fd);
    }
    if (err.empty()) err = "bind udp " + to_string(hp) + ": no usable address";
    return -1;
}

int udp_connect(const HostPort& hp, std::string& err) {
    AddrList al;
    if (!resolve(hp, SOCK_DGRAM, false, al, err)) return -1;
    for (addrinfo* a = al.ai; a; a = a->ai_next) {
        const int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0 && set_nonblock(fd)) return fd;
        err = "udp " + to_string(hp) + ": " + std::strerror(errno);
        close(fd);
    }
    if (err.empty()) err = "udp " + to_string(hp) + ": no usable address";
    return -1;
}

std::string peer_name(int fd) {
    sockaddr_storage ss{};
    socklen_t len = sizeof ss;
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return "?";
    char host[INET6_ADDRSTRLEN] = "?";
    uint16_t port = 0;
    if (ss.ss_family == AF_INET) {
        auto* s4 = reinterpret_cast<sockaddr_in*>(&ss);
        inet_ntop(AF_INET, &s4->sin_addr, host, sizeof host);
        port = ntohs(s4->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        auto* s6 = reinterpret_cast<sockaddr_in6*>(&ss);
        inet_ntop(AF_INET6, &s6->sin6_addr, host, sizeof host);
        port = ntohs(s6->sin6_port);
    }
    return std::string(host) + ":" + std::to_string(port);
}

}  // namespace jrt::net
