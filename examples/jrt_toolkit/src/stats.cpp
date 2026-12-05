#include "jrt/stats.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace jrt {
namespace {
// Nearest-rank percentile on sorted data.
double rank(const std::vector<double>& s, double q) {
    if (s.empty()) return 0;
    size_t i = size_t(std::ceil(q * double(s.size())));
    if (i > 0) --i;
    return s[std::min(i, s.size() - 1)];
}
}  // namespace

std::string to_json(const Summary& s) {
    char buf[256];
    std::snprintf(buf, sizeof buf,
                  "{\"n\":%zu,\"min\":%.3f,\"p50\":%.3f,\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f,"
                  "\"mean\":%.3f}",
                  s.n, s.min, s.p50, s.p95, s.p99, s.max, s.mean);
    return buf;
}

void Window::add(double v) {
    if (v_.size() < cap_) {
        v_.push_back(v);
    } else {
        v_[next_] = v;
        next_ = (next_ + 1) % cap_;
    }
}

Summary Window::summary() const {
    Summary s;
    s.n = v_.size();
    if (!s.n) return s;
    std::vector<double> sorted(v_);
    std::sort(sorted.begin(), sorted.end());
    s.min = sorted.front();
    s.max = sorted.back();
    s.p50 = rank(sorted, 0.50);
    s.p95 = rank(sorted, 0.95);
    s.p99 = rank(sorted, 0.99);
    double sum = 0;
    for (double v : sorted) sum += v;
    s.mean = sum / double(s.n);
    return s;
}

LogHist::LogHist(double lo, double hi, int per_decade)
    : lo_(lo), hi_(hi), per_decade_(per_decade) {
    const int n = int(std::ceil(std::log10(hi_ / lo_) * per_decade_)) + 2;
    b_.assign(size_t(n), 0);
}

int LogHist::bucket(double v) const {
    if (!(v > lo_)) return 0;
    if (v >= hi_) return int(b_.size()) - 1;
    return 1 + int(std::log10(v / lo_) * per_decade_);
}

void LogHist::add(double v) {
    if (n_ == 0) min_ = max_ = v;
    min_ = std::min(min_, v);
    max_ = std::max(max_, v);
    sum_ += v;
    ++n_;
    ++b_[size_t(std::clamp(bucket(v), 0, int(b_.size()) - 1))];
}

double LogHist::quantile(double q) const {
    if (!n_) return 0;
    const uint64_t target = std::max<uint64_t>(1, uint64_t(std::ceil(q * double(n_))));
    uint64_t acc = 0;
    for (size_t i = 0; i < b_.size(); ++i) {
        acc += b_[i];
        if (acc >= target) {
            if (i == 0) return min_;
            if (i == b_.size() - 1) return max_;
            // geometric midpoint of the bucket, clamped to observed range
            const double a = lo_ * std::pow(10.0, double(i - 1) / per_decade_);
            const double b = lo_ * std::pow(10.0, double(i) / per_decade_);
            return std::clamp(std::sqrt(a * b), min_, max_);
        }
    }
    return max_;
}

Summary LogHist::summary() const {
    Summary s;
    s.n = n_;
    if (!n_) return s;
    s.min = min_;
    s.max = max_;
    s.mean = sum_ / double(n_);
    s.p50 = quantile(0.50);
    s.p95 = quantile(0.95);
    s.p99 = quantile(0.99);
    return s;
}

void Jitter::add(double send, double recv) {
    const double transit = recv - send;
    if (have_) {
        const double d = std::fabs(transit - prev_transit_);
        j_ += (d - j_) / 16.0;
    }
    prev_transit_ = transit;
    have_ = true;
}

void Rate::trim(int64_t now_ns) {
    while (!ev_.empty() && now_ns - ev_.front().first > win_) {
        bytes_ -= ev_.front().second;
        ev_.pop_front();
    }
}

void Rate::add(int64_t now_ns, size_t bytes) {
    ev_.emplace_back(now_ns, bytes);
    bytes_ += bytes;
    trim(now_ns);
}

double Rate::fps(int64_t now_ns) {
    trim(now_ns);
    return double(ev_.size()) * 1e9 / double(win_);
}

double Rate::kbps(int64_t now_ns) {
    trim(now_ns);
    return double(bytes_) * 8.0 / 1000.0 * 1e9 / double(win_);
}

}  // namespace jrt
