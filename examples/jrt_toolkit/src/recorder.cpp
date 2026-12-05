#include "jrt/recorder.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>

#include "jrt/clock.hpp"
#include "jrt/crc.hpp"
#include "jrt/http.hpp"

namespace fs = std::filesystem;

namespace jrt::rec {
namespace {

std::string day_of(int64_t wall_ms) {
    const time_t s = time_t(wall_ms / 1000);
    tm t{};
    gmtime_r(&s, &t);
    char b[40];
    std::snprintf(b, sizeof b, "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
    return b;
}

std::string seg_name(int64_t wall_ms, uint32_t dur_ms, uint32_t init) {
    char b[64];
    std::snprintf(b, sizeof b, "%lld_%u_%08x.m4s", (long long)wall_ms, dur_ms, init);
    return b;
}

std::string init_name(uint32_t init) {
    char b[32];
    std::snprintf(b, sizeof b, "init_%08x.mp4", init);
    return b;
}

// "<wall>_<dur>_<init>.m4s" -> Entry fields; false if it is not one of ours.
bool parse_seg_name(const std::string& f, Entry& e) {
    long long w = 0;
    unsigned d = 0, i = 0;
    int used = 0;
    if (std::sscanf(f.c_str(), "%lld_%u_%8x.m4s%n", &w, &d, &i, &used) != 3 || size_t(used) != f.size()) return false;
    if (w <= 0 || d == 0 || d > 600'000) return false;
    e.wall_ms = w;
    e.dur_ms = d;
    e.init = i;
    e.file = f;
    return true;
}

bool write_file(const std::string& path, const std::vector<SharedBytes>& parts, bool sync) {
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = true;
    for (const SharedBytes& p : parts) {
        size_t off = 0;
        while (ok && p && off < p->size()) {
            const ssize_t n = ::write(fd, p->data() + off, p->size() - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = false;
            else off += size_t(n);
        }
    }
#if defined(__linux__)
    if (ok && sync) ok = ::fdatasync(fd) == 0;
#else
    if (ok && sync) ok = ::fsync(fd) == 0;
#endif
    ok = (::close(fd) == 0) && ok;
    // rename is atomic within a filesystem: readers see the old name absent or the whole file.
    if (ok) ok = ::rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) ::unlink(tmp.c_str());
    return ok;
}

}  // namespace

Recorder::Recorder(Options o, Waker* wake) : opt_(std::move(o)), wake_(wake), jobs_(std::max<size_t>(opt_.queue, 2)) {
    if (!enabled()) return;
    std::error_code ec;
    fs::create_directories(opt_.root, ec);
    rescan();
    writer_ = std::jthread([this](std::stop_token st) { writer(st); });
    for (int i = 0; i < std::max(1, opt_.read_threads); ++i)
        readers_.emplace_back([this](std::stop_token st) { reader(st); });
}

Recorder::~Recorder() {
    jobs_.close();  // the writer drains what was submitted, then exits
    for (auto& r : readers_) r.request_stop();
    rq_cv_.notify_all();
    // std::jthread joins on destruction: writer_ and readers_ finish here.
}

bool Recorder::submit(Job&& j) {
    if (!enabled()) return false;
    const size_t b = j.bytes;
    if (inflight_bytes_.fetch_add(b, std::memory_order_relaxed) + b > opt_.max_inflight_bytes) {
        inflight_bytes_.fetch_sub(b, std::memory_order_relaxed);
        dropped_bytes_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!jobs_.try_push(j)) {
        inflight_bytes_.fetch_sub(b, std::memory_order_relaxed);
        dropped_full_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    submitted_.fetch_add(1, std::memory_order_release);
    return true;
}

void Recorder::flush() {
    if (!enabled()) return;
    std::unique_lock lk(flush_mu_);
    flush_cv_.wait(lk, [&] {
        return processed_.load(std::memory_order_acquire) >= submitted_.load(std::memory_order_acquire);
    });
}

void Recorder::writer(std::stop_token) {
    while (auto j = jobs_.pop_wait()) {
        write_one(*j);
        inflight_bytes_.fetch_sub(j->bytes, std::memory_order_relaxed);
        retain();
        {
            std::lock_guard lk(flush_mu_);
            processed_.fetch_add(1, std::memory_order_release);
        }
        flush_cv_.notify_all();
    }
}

void Recorder::write_one(Job& j) {
    const auto t0 = std::chrono::steady_clock::now();
    if (!http::valid_stream_name(j.stream) || !j.init) return;
    const uint32_t init = crc32(j.init->data(), j.init->size());
    const std::string dir = opt_.root + "/" + j.stream;
    const std::string day = day_of(j.wall_ms);
    std::error_code ec;
    fs::create_directories(dir + "/" + day, ec);
    bool need_init;
    {
        std::shared_lock lk(idx_mu_);
        auto it = inits_written_.find(j.stream);
        need_init = it == inits_written_.end() || !it->second.count(init);
    }
    bool ok = true;
    if (need_init) ok = write_file(dir + "/" + init_name(init), {j.init}, opt_.fsync);
    Entry e;
    e.wall_ms = j.wall_ms;
    e.dur_ms = j.dur_ms;
    e.init = init;
    e.day = day;
    e.file = seg_name(j.wall_ms, j.dur_ms, init);
    for (const auto& p : j.parts) e.bytes += p ? p->size() : 0;
    ok = ok && write_file(dir + "/" + day + "/" + e.file, j.parts, opt_.fsync);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::unique_lock lk(idx_mu_);
    if (need_init && ok) inits_written_[j.stream][init] = true;
    if (!ok) {
        ++st_.write_errors;
        return;
    }
    auto& q = idx_[j.stream];
    // Keep each stream's index sorted by start time (segments arrive in order;
    // the check only matters for a clock that stepped backwards).
    if (!q.empty() && q.back().wall_ms > e.wall_ms) {
        auto pos = std::upper_bound(q.begin(), q.end(), e.wall_ms,
                                    [](int64_t w, const Entry& x) { return w < x.wall_ms; });
        q.insert(pos, e);
    } else {
        q.push_back(e);
    }
    st_.total_bytes += e.bytes;
    ++st_.segments;
    ++st_.written;
    st_.last_write_ms = ms;
    st_.max_write_ms = std::max(st_.max_write_ms, ms);
}

void Recorder::retain() {
    const int64_t now = wall_ms();
    for (;;) {
        std::string victim_path;
        {
            std::unique_lock lk(idx_mu_);
            const bool over_bytes = st_.total_bytes > opt_.max_bytes;
            // Globally oldest segment across streams.
            std::deque<Entry>* oldest = nullptr;
            std::string name;
            for (auto& [s, q] : idx_)
                if (!q.empty() && (!oldest || q.front().wall_ms < oldest->front().wall_ms)) {
                    oldest = &q;
                    name = s;
                }
            if (!oldest) return;
            const bool too_old = opt_.max_age_s > 0 && now - oldest->front().wall_ms > int64_t(opt_.max_age_s * 1000);
            if (!over_bytes && !too_old) return;
            const Entry e = oldest->front();
            oldest->pop_front();
            st_.total_bytes -= std::min(st_.total_bytes, e.bytes);
            --st_.segments;
            ++st_.evicted;
            victim_path = opt_.root + "/" + name + "/" + e.day + "/" + e.file;
        }
        ::unlink(victim_path.c_str());  // outside the lock: the loop keeps serving while we touch the disk
        ::rmdir(victim_path.substr(0, victim_path.rfind('/')).c_str());  // only succeeds once the day is empty
    }
}

void Recorder::rescan() {
    std::error_code ec;
    std::unique_lock lk(idx_mu_);
    for (const auto& sd : fs::directory_iterator(opt_.root, ec)) {
        if (!sd.is_directory()) continue;
        const std::string stream = sd.path().filename().string();
        if (!http::valid_stream_name(stream)) continue;
        auto& q = idx_[stream];
        for (const auto& f : fs::directory_iterator(sd.path(), ec)) {
            const std::string fn = f.path().filename().string();
            unsigned crc = 0;
            int used = 0;
            if (f.is_regular_file() && std::sscanf(fn.c_str(), "init_%8x.mp4%n", &crc, &used) == 1 &&
                size_t(used) == fn.size())
                inits_written_[stream][crc] = true;
            if (!f.is_directory()) continue;
            for (const auto& g : fs::directory_iterator(f.path(), ec)) {
                Entry e;
                if (!g.is_regular_file() || !parse_seg_name(g.path().filename().string(), e)) continue;
                e.day = fn;
                e.bytes = uint64_t(g.file_size(ec));
                q.push_back(e);
                st_.total_bytes += e.bytes;
                ++st_.segments;
            }
        }
        std::sort(q.begin(), q.end(), [](const Entry& a, const Entry& b) { return a.wall_ms < b.wall_ms; });
    }
}

std::vector<Entry> Recorder::range(const std::string& stream, int64_t from, int64_t to) const {
    std::vector<Entry> out;
    std::shared_lock lk(idx_mu_);
    auto it = idx_.find(stream);
    if (it == idx_.end()) return out;
    const auto& q = it->second;
    // First entry that could overlap: start + longest plausible duration > from.
    auto pos = std::lower_bound(q.begin(), q.end(), from - 600'000,
                                [](const Entry& e, int64_t w) { return e.wall_ms < w; });
    for (; pos != q.end() && pos->wall_ms < to; ++pos)
        if (pos->wall_ms + int64_t(pos->dur_ms) > from) out.push_back(*pos);
    return out;
}

std::vector<Span> Recorder::spans(const std::string& stream, int64_t max_gap_ms) const {
    std::vector<Span> out;
    std::shared_lock lk(idx_mu_);
    auto it = idx_.find(stream);
    if (it == idx_.end()) return out;
    for (const Entry& e : it->second) {
        const int64_t end = e.wall_ms + int64_t(e.dur_ms);
        if (!out.empty() && e.wall_ms - out.back().to_ms <= max_gap_ms) out.back().to_ms = std::max(out.back().to_ms, end);
        else out.push_back({e.wall_ms, end});
    }
    return out;
}

std::vector<std::string> Recorder::streams() const {
    std::vector<std::string> out;
    std::shared_lock lk(idx_mu_);
    for (const auto& [s, q] : idx_)
        if (!q.empty()) out.push_back(s);
    return out;
}

std::optional<std::string> Recorder::path_of(const std::string& stream, const std::string& file) const {
    if (!http::valid_stream_name(stream)) return std::nullopt;
    std::shared_lock lk(idx_mu_);
    unsigned crc = 0;
    int used = 0;
    if (std::sscanf(file.c_str(), "init_%8x.mp4%n", &crc, &used) == 1 && size_t(used) == file.size()) {
        auto it = inits_written_.find(stream);
        if (it != inits_written_.end() && it->second.count(crc)) return opt_.root + "/" + stream + "/" + file;
        return std::nullopt;
    }
    Entry key;
    if (!parse_seg_name(file, key)) return std::nullopt;
    auto it = idx_.find(stream);
    if (it == idx_.end()) return std::nullopt;
    const auto& q = it->second;
    auto pos = std::lower_bound(q.begin(), q.end(), key.wall_ms,
                                [](const Entry& e, int64_t w) { return e.wall_ms < w; });
    for (; pos != q.end() && pos->wall_ms == key.wall_ms; ++pos)
        if (pos->file == file) return opt_.root + "/" + stream + "/" + pos->day + "/" + file;
    return std::nullopt;
}

void Recorder::read_async(uint64_t ticket, std::string path) {
    {
        std::lock_guard lk(rq_mu_);
        rq_.emplace_back(ticket, std::move(path));
    }
    rq_cv_.notify_one();
}

void Recorder::reader(std::stop_token st) {
    for (;;) {
        std::pair<uint64_t, std::string> req;
        {
            std::unique_lock lk(rq_mu_);
            // condition_variable_any + stop_token: request_stop() wakes this wait.
            if (!rq_cv_.wait(lk, st, [&] { return !rq_.empty(); })) return;
            req = std::move(rq_.front());
            rq_.pop_front();
        }
        ReadResult r;
        r.ticket = req.first;
        const int fd = ::open(req.second.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            struct stat sb{};
            if (::fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_size < (int64_t(64) << 20)) {
                auto b = std::make_shared<Bytes>(size_t(sb.st_size));
                size_t off = 0;
                while (off < b->size()) {
                    const ssize_t n = ::pread(fd, b->data() + off, b->size() - off, off_t(off));
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    off += size_t(n);
                }
                if (off == b->size()) r.data = std::move(b);
            }
            ::close(fd);
        }
        // The loop drains completions every wakeup, so a full queue clears fast.
        while (!reads_done_.try_push(r)) {
            if (st.stop_requested()) return;
            std::this_thread::yield();
        }
        if (wake_) wake_->wake();
    }
}

Stats Recorder::stats() const {
    std::shared_lock lk(idx_mu_);
    Stats s = st_;
    s.dropped_full = dropped_full_.load(std::memory_order_relaxed);
    s.dropped_bytes = dropped_bytes_.load(std::memory_order_relaxed);
    return s;
}

}  // namespace jrt::rec
