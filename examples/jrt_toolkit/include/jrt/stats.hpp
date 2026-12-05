// =============================================================================
// jrt/stats.hpp   latency percentiles, RFC 3550 jitter, rate meters
// =============================================================================
// Window  : exact percentiles over the most recent `cap` samples (periodic
//           reports). Nearest-rank on a sorted copy; fine for thousands.
// LogHist : whole-run percentiles in O(1) memory: log-spaced buckets (default
//           100 per decade, ~2.3% relative resolution), so a 10-hour run costs
//           the same as a 10-second one. min/max/mean are exact.
// Jitter  : RFC 3550 s6.4.1 interarrival jitter, J += (|D| - J) / 16, with
//           D = (Rj - Ri) - (Sj - Si). Units are whatever you feed it.
// Rate    : frames/s and kbit/s over a sliding window.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace jrt {

struct Summary {
    size_t n = 0;
    double min = 0, p50 = 0, p95 = 0, p99 = 0, max = 0, mean = 0;
};
std::string to_json(const Summary& s);  // {"n":..,"min":..,"p50":..,...}

class Window {
   public:
    explicit Window(size_t cap = 4096) : cap_(cap) {}
    void add(double v);
    Summary summary() const;
    size_t size() const { return v_.size(); }
    void clear() {
        v_.clear();
        next_ = 0;
    }

   private:
    size_t cap_;
    size_t next_ = 0;
    std::vector<double> v_;
};

class LogHist {
   public:
    LogHist(double lo = 1e-3, double hi = 1e5, int per_decade = 100);
    void add(double v);
    double quantile(double q) const;  // q in [0,1]
    Summary summary() const;
    size_t size() const { return n_; }

   private:
    int bucket(double v) const;
    double lo_, hi_;
    int per_decade_;
    std::vector<uint64_t> b_;
    size_t n_ = 0;
    double min_ = 0, max_ = 0, sum_ = 0;
};

class Jitter {
   public:
    void add(double send, double recv);
    double value() const { return j_; }

   private:
    bool have_ = false;
    double prev_transit_ = 0, j_ = 0;
};

class Rate {
   public:
    explicit Rate(int64_t window_ns = 1'000'000'000) : win_(window_ns) {}
    void add(int64_t now_ns, size_t bytes);
    double fps(int64_t now_ns);
    double kbps(int64_t now_ns);

   private:
    void trim(int64_t now_ns);
    int64_t win_;
    std::deque<std::pair<int64_t, size_t>> ev_;
    size_t bytes_ = 0;
};

}  // namespace jrt
