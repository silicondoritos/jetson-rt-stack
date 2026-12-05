#include <sys/socket.h>
#include <unistd.h>

#include "jrt/out.hpp"
#include "jrt/wire.hpp"
#include "jrt_test.hpp"

using namespace jrt;

// A pong is stamped (t3 + CRC) when its first byte is written, and the bytes
// on the wire are a valid JRT1 frame; video items keep the shared payload.
JRT_TEST(out_flush_stamps_pong_and_writes_valid_frames) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    SendQueue q;
    wire::PingPayload req{9, 1000, 0, 0};
    q.push_control(pong_item(req, 2000, false));
    const Bytes au = {0, 0, 0, 1, 0x65, 0x88, 0x11};
    wire::Header h;
    h.flags = wire::flag::Key;
    h.seq = 5;
    h.len = uint32_t(au.size());
    h.crc = 0;
    auto v = make_frame(h, au.data(), au.size());  // to get the CRC
    wire::decode(v.data(), v.size(), h);
    q.push_video(frame_item(h, std::make_shared<const Bytes>(au), false), 0);
    CHECK(flush(sv[0], q) == FlushResult::Drained);

    uint8_t buf[512];
    const ssize_t n = read(sv[1], buf, sizeof buf);
    CHECK(n > 0);
    wire::Reader rd(true);  // CRC verified
    rd.feed(buf, size_t(n));
    wire::Frame f;
    CHECK(rd.next(f) == wire::Status::Ok);
    CHECK(f.h.type == wire::Type::Pong);
    wire::PingPayload pp;
    CHECK(wire::decode_ping(f.payload.data(), f.payload.size(), pp));
    CHECK_EQ(pp.id, 9u);
    CHECK_EQ(pp.t1, 1000);
    CHECK_EQ(pp.t2, 2000);
    CHECK(pp.t3 > 2000);  // stamped at send time from CLOCK_MONOTONIC
    CHECK(rd.next(f) == wire::Status::Ok);
    CHECK(f.h.type == wire::Type::Video);
    CHECK_EQ(f.h.seq, 5u);
    CHECK(f.payload == au);
    close(sv[0]);
    close(sv[1]);
}

JRT_TEST(out_websocket_framing_wraps_wire_frame) {
    const Bytes p(300, 7);
    OutItem it = control_item(wire::Type::Stats, p.data(), p.size(), true, 1);
    // 300 + 40 = 340 > 125 -> 4-byte WS header, then the wire header
    CHECK_EQ(int(it.prefix[0]), 0x82);
    CHECK_EQ(int(it.prefix[1]), 126);
    CHECK_EQ(int(it.prefix[2]) * 256 + int(it.prefix[3]), 340);
    CHECK_EQ(int(it.prefix[4]), 'J');
    CHECK_EQ(it.prefix_len, uint8_t(4 + wire::kHeaderSize));
    CHECK_EQ(it.coalesce, 1);
}
