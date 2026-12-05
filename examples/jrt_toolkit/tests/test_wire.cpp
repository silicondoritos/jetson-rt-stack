#include <cstring>
#include <string>

#include "jrt/crc.hpp"
#include "jrt/wire.hpp"
#include "jrt_test.hpp"

using namespace jrt;

JRT_TEST(crc32_check_value) {
    const char* s = "123456789";
    CHECK_EQ(crc32(reinterpret_cast<const uint8_t*>(s), 9), 0xCBF43926u);
    // incremental == one-shot
    const uint32_t a = crc32(reinterpret_cast<const uint8_t*>(s), 4);
    CHECK_EQ(crc32(reinterpret_cast<const uint8_t*>(s) + 4, 5, a), 0xCBF43926u);
}

JRT_TEST(crc8_check_value) {
    const char* s = "123456789";
    CHECK_EQ(int(crc8(reinterpret_cast<const uint8_t*>(s), 9)), 0xF4);
}

JRT_TEST(wire_header_roundtrip) {
    wire::Header h;
    h.type = wire::Type::Video;
    h.flags = wire::flag::Key | wire::flag::Config;
    h.seq = 0xDEADBEEF;
    h.len = 1234;
    h.src_ns = 0x0102030405060708LL;
    h.relay_ns = -5;
    h.uplink_us = -1;
    h.crc = 0xA5A5A5A5;
    uint8_t buf[wire::kHeaderSize];
    wire::encode(h, buf);
    CHECK_EQ(buf[0], 'J');
    CHECK_EQ(buf[3], '1');
    wire::Header d;
    CHECK(wire::decode(buf, sizeof buf, d) == wire::Status::Ok);
    CHECK(d.type == h.type);
    CHECK_EQ(d.flags, h.flags);
    CHECK_EQ(d.seq, h.seq);
    CHECK_EQ(d.len, h.len);
    CHECK_EQ(d.src_ns, h.src_ns);
    CHECK_EQ(d.relay_ns, h.relay_ns);
    CHECK_EQ(d.uplink_us, h.uplink_us);
    CHECK_EQ(d.crc, h.crc);
}

JRT_TEST(wire_decode_rejects_garbage) {
    uint8_t buf[wire::kHeaderSize] = {};
    wire::Header d;
    CHECK(wire::decode(buf, 10, d) == wire::Status::NeedMore);
    CHECK(wire::decode(buf, sizeof buf, d) == wire::Status::BadMagic);
    wire::Header h;
    wire::encode(h, buf);
    buf[4] = 9;
    CHECK(wire::decode(buf, sizeof buf, d) == wire::Status::BadVersion);
    wire::encode(h, buf);
    buf[5] = 99;
    CHECK(wire::decode(buf, sizeof buf, d) == wire::Status::BadType);
    h.len = wire::kMaxPayload + 1;
    wire::encode(h, buf);
    CHECK(wire::decode(buf, sizeof buf, d) == wire::Status::TooLarge);
}

JRT_TEST(wire_reader_reassembles_byte_by_byte) {
    std::string a = "first payload", b(5000, 'x');
    wire::Header h;
    h.seq = 1;
    auto f1 = wire::make_frame(h, reinterpret_cast<const uint8_t*>(a.data()), a.size());
    h.seq = 2;
    h.type = wire::Type::Meta;
    auto f2 = wire::make_frame(h, reinterpret_cast<const uint8_t*>(b.data()), b.size());
    std::vector<uint8_t> stream(f1);
    stream.insert(stream.end(), f2.begin(), f2.end());

    wire::Reader r;
    wire::Frame out;
    int got = 0;
    for (uint8_t byte : stream) {
        r.feed(&byte, 1);
        while (r.next(out) == wire::Status::Ok) {
            ++got;
            if (got == 1) {
                CHECK_EQ(out.h.seq, 1u);
                CHECK_EQ(std::string(out.payload.begin(), out.payload.end()), a);
            } else {
                CHECK(out.h.type == wire::Type::Meta);
                CHECK_EQ(out.payload.size(), b.size());
            }
        }
    }
    CHECK_EQ(got, 2);
    CHECK_EQ(r.buffered(), size_t(0));
}

JRT_TEST(wire_reader_detects_corruption) {
    std::string a = "payload";
    auto f = wire::make_frame({}, reinterpret_cast<const uint8_t*>(a.data()), a.size());
    f.back() ^= 0x01;
    wire::Reader r;
    r.feed(f.data(), f.size());
    wire::Frame out;
    CHECK(r.next(out) == wire::Status::BadCrc);
    wire::Reader lax(false);
    lax.feed(f.data(), f.size());
    CHECK(lax.next(out) == wire::Status::Ok);
}

JRT_TEST(wire_ping_roundtrip) {
    wire::PingPayload p{7, 100, -200, 300};
    uint8_t buf[wire::kPingSize];
    wire::encode_ping(p, buf);
    wire::PingPayload q;
    CHECK(wire::decode_ping(buf, sizeof buf, q));
    CHECK_EQ(q.id, 7u);
    CHECK_EQ(q.t1, 100);
    CHECK_EQ(q.t2, -200);
    CHECK_EQ(q.t3, 300);
    CHECK(!wire::decode_ping(buf, 10, q));
}
