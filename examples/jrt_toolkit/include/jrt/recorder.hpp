// =============================================================================
// jrt/recorder.hpp   rolling CMAF recording with retention, off the real-time loop
// =============================================================================
// Every complete live segment is also a recording: the packager's segment
// bytes are written, unchanged, as
//
//   <root>/<stream>/<YYYY-MM-DD>/<wall_ms>_<dur_ms>_<init>.m4s
//   <root>/<stream>/init_<init>.mp4        (init named by CRC-32 of its bytes)
//
// so the file name alone carries the index (start, duration, init), the
// directory can be rebuilt after a restart by listing it, and any player can
// open a recording with the right init segment in front.
//
// Threads, and why each primitive:
//   network loop ──try_push──▶ BoundedMpsc<Job> ──▶ writer thread (one)
//     never blocks: a full queue, or more than max_inflight_bytes waiting,
//     drops the segment and counts it. Disk stalls (an SD card's write cliff)
//     cost recordings, never live latency.
//   writer thread: write tmp + rename (a reader never sees half a file),
//     optional fdatasync, index update under a std::shared_mutex (writers are
//     rare, the loop reads the index for every playback request), then the
//     retention sweep (oldest first across all streams, by total bytes and by
//     age).
//   read pool (N threads): the loop never touches the disk for playback.
//     Requests go through a mutex + condition_variable_any queue (consumers
//     block, and the stop_token wakes them for shutdown); results come back on
//     a second BoundedMpsc, many producers to the loop, followed by a
//     Waker::wake() that the loop sees as one readable fd.
// =============================================================================
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "jrt/mpsc.hpp"
#include "jrt/poller.hpp"

namespace jrt::rec {

using Bytes = std::vector<uint8_t>;
using SharedBytes = std::shared_ptr<const Bytes>;

struct Options {
    std::string root;                    // "" = recording off
    uint64_t max_bytes = 8ull << 30;     // total across streams
    double max_age_s = 0;                // 0 = no age limit
    bool fsync = false;                  // fdatasync each segment (power-loss safety vs write latency)
    size_t queue = 256;                  // segments waiting for the writer
    size_t max_inflight_bytes = 256u << 20;
    int read_threads = 2;
};

struct Job {
    std::string stream;
    SharedBytes init;  // the init segment these parts decode with
    std::vector<SharedBytes> parts;
    int64_t wall_ms = 0;
    uint32_t dur_ms = 0;
    size_t bytes = 0;
};

struct Entry {
    int64_t wall_ms = 0;
    uint32_t dur_ms = 0;
    uint64_t bytes = 0;
    uint32_t init = 0;  // CRC-32 of the init segment
    std::string day;    // directory
    std::string file;   // name within it
};

struct Span {
    int64_t from_ms, to_ms;
};

struct Stats {
    uint64_t written = 0, dropped_full = 0, dropped_bytes = 0, write_errors = 0, evicted = 0;
    uint64_t total_bytes = 0, segments = 0;
    double last_write_ms = 0, max_write_ms = 0;
};

struct ReadResult {
    uint64_t ticket = 0;
    SharedBytes data;  // null: not found / I/O error
};

class Recorder {
   public:
    // `wake` is the network loop's Waker: poked after every read completion.
    Recorder(Options o, Waker* wake);
    ~Recorder();  // stops and joins every thread (std::jthread)
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    bool enabled() const { return !opt_.root.empty(); }

    // Network loop. false: dropped (queue full or too many bytes in flight).
    bool submit(Job&& j);

    // Any thread (shared lock): segments overlapping [from, to], in time order.
    std::vector<Entry> range(const std::string& stream, int64_t from_ms, int64_t to_ms) const;
    std::vector<Span> spans(const std::string& stream, int64_t max_gap_ms = 1500) const;
    std::vector<std::string> streams() const;
    // Resolve a file name from a playlist to its path, only if the index knows it.
    std::optional<std::string> path_of(const std::string& stream, const std::string& file) const;

    // Network loop: queue a whole-file read; the result arrives via poll_read().
    void read_async(uint64_t ticket, std::string path);
    std::optional<ReadResult> poll_read() { return reads_done_.try_pop(); }

    Stats stats() const;
    // Blocks until everything submitted so far is on disk (tests, shutdown).
    void flush();

   private:
    void writer(std::stop_token st);
    void reader(std::stop_token st);
    void rescan();
    void write_one(Job& j);
    void retain();

    Options opt_;
    Waker* wake_;
    BoundedMpsc<Job> jobs_;
    std::atomic<size_t> inflight_bytes_{0};
    std::atomic<uint64_t> submitted_{0}, processed_{0};
    std::atomic<uint64_t> dropped_full_{0}, dropped_bytes_{0};

    mutable std::shared_mutex idx_mu_;  // guards idx_, inits_written_, st_ (written by the writer thread)
    std::map<std::string, std::deque<Entry>> idx_;
    std::map<std::string, std::map<uint32_t, bool>> inits_written_;
    Stats st_;

    std::mutex flush_mu_;
    std::condition_variable flush_cv_;

    std::mutex rq_mu_;
    std::condition_variable_any rq_cv_;
    std::deque<std::pair<uint64_t, std::string>> rq_;
    BoundedMpsc<ReadResult> reads_done_{1024};

    std::jthread writer_;
    std::vector<std::jthread> readers_;
};

}  // namespace jrt::rec
