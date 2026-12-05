#include "jrt/out.hpp"

#include <sys/uio.h>

#include <cerrno>
#include <cstring>
#include <memory>

#include "jrt/bytes.hpp"
#include "jrt/clock.hpp"
#include "jrt/crc.hpp"
#include "jrt/ws.hpp"

namespace jrt {

OutItem frame_item(const wire::Header& h, SharedBytes payload, bool ws) {
    OutItem it;
    size_t off = 0;
    if (ws) off = ws::frame_header(ws::kBinary, wire::kHeaderSize + h.len, it.prefix.data());
    wire::encode(h, it.prefix.data() + off);
    it.prefix_len = uint8_t(off + wire::kHeaderSize);
    it.flags_off = int16_t(off + wire::kFlagsOffset);
    it.key = (h.flags & wire::flag::Key) != 0;
    it.payload = std::move(payload);
    return it;
}

OutItem control_item(wire::Type type, const uint8_t* p, size_t n, bool ws, int coalesce) {
    wire::Header h;
    h.type = type;
    h.len = uint32_t(n);
    h.crc = crc32(p, n);
    OutItem it = frame_item(h, std::make_shared<const Bytes>(p, p + n), ws);
    it.coalesce = coalesce;
    it.flags_off = -1;
    return it;
}

namespace {
OutItem ping_like(wire::Type type, const wire::PingPayload& pp, bool ws) {
    OutItem it;
    size_t off = 0;
    if (ws) off = ws::frame_header(ws::kBinary, wire::kHeaderSize + wire::kPingSize, it.prefix.data());
    uint8_t* hdr = it.prefix.data() + off;
    uint8_t* body = hdr + wire::kHeaderSize;
    wire::encode_ping(pp, body);
    wire::Header h;
    h.type = type;
    h.len = uint32_t(wire::kPingSize);
    h.crc = crc32(body, wire::kPingSize);
    wire::encode(h, hdr);
    it.prefix_len = uint8_t(off + wire::kHeaderSize + wire::kPingSize);
    return it;
}
}  // namespace

OutItem pong_item(const wire::PingPayload& req, int64_t t2_ns, bool ws) {
    wire::PingPayload p = req;
    p.t2 = t2_ns;
    p.t3 = t2_ns;
    OutItem it = ping_like(wire::Type::Pong, p, ws);
    it.pong_t3_off = int16_t(it.prefix_len - wire::kPingSize + wire::kPingT3Offset);
    return it;
}

OutItem ping_item(uint32_t id, int64_t t1_ns, bool ws) {
    wire::PingPayload p;
    p.id = id;
    p.t1 = t1_ns;
    return ping_like(wire::Type::Ping, p, ws);
}

OutItem raw_item(const uint8_t* p, size_t n) {
    OutItem it;
    if (n <= it.prefix.size()) {
        std::memcpy(it.prefix.data(), p, n);
        it.prefix_len = uint8_t(n);
    } else {
        it.payload = std::make_shared<const Bytes>(p, p + n);
    }
    return it;
}

namespace {
// Stamp t3 and re-CRC a pong right before its first byte leaves.
void finalize(OutItem& it) {
    if (it.pong_t3_off < 0 || it.sent != 0) return;
    uint8_t* t3 = it.prefix.data() + it.pong_t3_off;
    put_u64(t3, uint64_t(mono_ns()));
    uint8_t* body = t3 - wire::kPingT3Offset;
    uint8_t* hdr = body - wire::kHeaderSize;
    put_u32(hdr + 36, crc32(body, wire::kPingSize));
    it.pong_t3_off = -1;
}
}  // namespace

FlushResult flush(int fd, SendQueue& q) {
    for (int guard = 0; guard < 4096; ++guard) {
        OutItem* it = q.head();
        if (!it) return FlushResult::Drained;
        finalize(*it);
        iovec iov[2];
        int cnt = 0;
        size_t sent = it->sent;
        if (sent < it->prefix_len) {
            iov[cnt++] = {it->prefix.data() + sent, it->prefix_len - sent};
            sent = 0;
        } else {
            sent -= it->prefix_len;
        }
        if (it->payload && sent < it->payload->size())
            iov[cnt++] = {const_cast<uint8_t*>(it->payload->data()) + sent, it->payload->size() - sent};
        if (cnt == 0) {  // zero-length item
            q.advance(0);
            continue;
        }
        const ssize_t n = writev(fd, iov, cnt);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return FlushResult::WouldBlock;
            if (errno == EINTR) continue;
            return FlushResult::Error;
        }
        q.advance(size_t(n));
    }
    return FlushResult::WouldBlock;  // yield; caller will be woken again
}

}  // namespace jrt
