// Recorder: file layout, index queries, retention across streams, rebuild by
// rescanning after a restart, bounded submission, and the async read pool
// waking a Poller. Runs against a scratch directory; TSan covers the
// writer / reader / loop threads.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <thread>

#include "jrt/poller.hpp"
#include "jrt/recorder.hpp"
#include "jrt_test.hpp"

using namespace jrt;
namespace fs = std::filesystem;

namespace {

struct Scratch {
    fs::path dir;
    Scratch() {
        std::random_device rd;
        dir = fs::temp_directory_path() / ("jrt_rec_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(dir);
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

rec::SharedBytes bytes(size_t n, uint8_t v) { return std::make_shared<const rec::Bytes>(n, v); }

const int64_t kT0 = 1'765'000'000'000;  // 2025-12-06

rec::Job job(const std::string& s, int64_t wall, rec::SharedBytes init, size_t size = 1000) {
    rec::Job j;
    j.stream = s;
    j.init = std::move(init);
    j.parts = {bytes(size / 2, uint8_t(wall)), bytes(size - size / 2, uint8_t(wall >> 8))};
    j.wall_ms = wall;
    j.dur_ms = 1000;
    j.bytes = size;
    return j;
}

size_t files_under(const fs::path& p) {
    size_t n = 0;
    for (auto& e : fs::recursive_directory_iterator(p))
        if (e.is_regular_file() && e.path().extension() == ".m4s") ++n;
    return n;
}

}  // namespace

JRT_TEST(recorder_writes_indexes_and_answers_ranges) {
    Scratch t;
    rec::Options o;
    o.root = t.dir.string();
    rec::Recorder r(o, nullptr);
    const auto init = bytes(100, 7);
    for (int i = 0; i < 10; ++i) CHECK(r.submit(job("cam1", kT0 + i * 1000, init)));
    for (int i = 0; i < 3; ++i) CHECK(r.submit(job("cam1", kT0 + 60'000 + i * 1000, init)));  // after a 50 s hole
    CHECK(r.submit(job("cam2", kT0, init)));
    r.submit(job("../x", kT0, init));  // queued, then refused by the writer: never a path outside root
    r.flush();
    const auto st = r.stats();
    CHECK_EQ(st.segments, uint64_t(14));
    CHECK_EQ(st.write_errors, uint64_t(0));
    CHECK(!fs::exists(t.dir / ".." / "x"));
    CHECK_EQ(files_under(t.dir), size_t(14));
    CHECK(fs::exists(t.dir / "cam1" / "2025-12-06"));

    const auto all = r.range("cam1", kT0, kT0 + 100'000);
    CHECK_EQ(all.size(), size_t(13));
    const auto mid = r.range("cam1", kT0 + 2500, kT0 + 4500);  // overlaps segments 2, 3, 4
    CHECK_EQ(mid.size(), size_t(3));
    CHECK(!mid.empty() && mid.front().wall_ms == kT0 + 2000);
    const auto sp = r.spans("cam1");
    CHECK_EQ(sp.size(), size_t(2));
    CHECK(sp.size() == 2 && sp[0].from_ms == kT0 && sp[0].to_ms == kT0 + 10'000 && sp[1].from_ms == kT0 + 60'000);
    CHECK_EQ(r.streams().size(), size_t(2));

    CHECK(r.path_of("cam1", all.front().file).has_value());
    char init_file[24];
    std::snprintf(init_file, sizeof init_file, "init_%08x.mp4", all.front().init);
    CHECK(r.path_of("cam1", init_file).has_value());
    CHECK(!r.path_of("cam2", all.back().file));  // a cam1 file is not reachable through cam2
    CHECK(!r.path_of("cam1", "../cam2/" + all.front().file));
    CHECK(!r.path_of("..", all.front().file));
    CHECK(!r.path_of("cam1", "init_00000000.mp4"));
}

JRT_TEST(recorder_retention_evicts_globally_oldest_and_rescans) {
    Scratch t;
    rec::Options o;
    o.root = t.dir.string();
    o.max_bytes = 10'000;  // ten 1000-byte segments
    {
        rec::Recorder r(o, nullptr);
        const auto init = bytes(100, 1);
        for (int i = 0; i < 8; ++i) r.submit(job("a", kT0 + i * 1000, init));
        for (int i = 0; i < 8; ++i) r.submit(job("b", kT0 + 500 + i * 1000, init));
        r.flush();
        const auto st = r.stats();
        CHECK_EQ(st.segments, uint64_t(10));
        CHECK_EQ(st.evicted, uint64_t(6));
        CHECK(st.total_bytes <= o.max_bytes);
        // oldest first across both streams: a and b each lose their first three
        const auto a = r.range("a", 0, kT0 + 100'000), b = r.range("b", 0, kT0 + 100'000);
        CHECK_EQ(a.size(), size_t(5));
        CHECK_EQ(b.size(), size_t(5));
        CHECK(!a.empty() && a.front().wall_ms == kT0 + 3000);
        CHECK_EQ(files_under(t.dir), size_t(10));
    }
    // A new process finds the same index on disk.
    rec::Recorder r2(o, nullptr);
    const auto st = r2.stats();
    CHECK_EQ(st.segments, uint64_t(10));
    CHECK_EQ(st.total_bytes, uint64_t(10'000));
    const auto a = r2.range("a", 0, kT0 + 100'000);
    CHECK(a.size() == 5 && a.front().wall_ms == kT0 + 3000 && a.front().dur_ms == 1000);
    CHECK(r2.path_of("a", a.front().file).has_value());
}

JRT_TEST(recorder_submit_is_bounded) {
    Scratch t;
    rec::Options o;
    o.root = t.dir.string();
    o.max_inflight_bytes = 2500;
    rec::Recorder r(o, nullptr);
    const auto init = bytes(10, 1);
    // A segment bigger than the whole budget can never be waiting, so it is refused outright.
    CHECK(!r.submit(job("cam", kT0 - 5000, init, 3000)));
    // A burst: at least two 1000-byte segments fit. How many more get in depends on how fast the writer
    // drains between submits (on a slow sanitizer build, all of them), so only the accounting is exact.
    int ok = 0;
    for (int i = 0; i < 50; ++i) ok += r.submit(job("cam", kT0 + i * 1000, init));
    r.flush();
    const auto st = r.stats();
    CHECK(ok >= 2);
    CHECK_EQ(st.written, uint64_t(ok));
    CHECK_EQ(st.written + st.dropped_bytes, uint64_t(51));
}

JRT_TEST(recorder_async_reads_wake_the_loop) {
    Scratch t;
    rec::Options o;
    o.root = t.dir.string();
    o.read_threads = 3;
    Waker w;
    Poller p;
    CHECK(p.add(w.fd(), true, false));
    rec::Recorder r(o, &w);
    r.submit(job("cam", kT0, bytes(10, 1), 3000));
    r.flush();
    const auto e = r.range("cam", 0, kT0 + 10'000);
    CHECK_EQ(e.size(), size_t(1));
    if (e.empty()) return;
    const std::string path = *r.path_of("cam", e[0].file);
    const int n = 64;
    for (int i = 0; i < n; ++i) r.read_async(uint64_t(i), i % 8 == 7 ? path + ".missing" : path);
    int got = 0, missing = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    PollEvent ev[4];
    while (got < n && std::chrono::steady_clock::now() < deadline) {
        if (p.wait(ev, 100) > 0) w.drain();
        while (auto res = r.poll_read()) {
            ++got;
            if (!res->data) ++missing;
            else CHECK(res->data->size() == 3000 && (*res->data)[0] == uint8_t(kT0) && (*res->data)[2999] == uint8_t(kT0 >> 8));
        }
    }
    CHECK_EQ(got, n);
    CHECK_EQ(missing, n / 8);
}
