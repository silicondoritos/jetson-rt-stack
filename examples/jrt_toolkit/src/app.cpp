#include "jrt/app.hpp"

#include <sched.h>
#include <signal.h>

#include <cerrno>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "jrt/clock.hpp"

namespace jrt::app {

std::atomic<bool> g_stop{false};
// Written from a signal handler: only lock-free atomics are async-signal-safe.
static_assert(std::atomic<bool>::is_always_lock_free);

namespace {
const char* g_tag = "jrt";
const int64_t g_t0 = mono_ns();
void on_signal(int) { g_stop.store(true); }
}  // namespace

Args::Args(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            help_ = true;
            continue;
        }
        if (a.rfind("--", 0) != 0) {
            kv_["<positional>"] = a;
            continue;
        }
        const size_t eq = a.find('=');
        if (eq != std::string::npos) {
            kv_[a.substr(2, eq - 2)] = a.substr(eq + 1);
        } else if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
            kv_[a.substr(2)] = argv[++i];
        } else {
            flags_.insert(a.substr(2));
        }
    }
}

bool Args::flag(const std::string& n) {
    used_.insert(n);
    if (flags_.count(n)) return true;
    auto it = kv_.find(n);
    return it != kv_.end() && (it->second == "1" || it->second == "true" || it->second == "on");
}

std::string Args::str(const std::string& n, const std::string& def) {
    used_.insert(n);
    auto it = kv_.find(n);
    return it == kv_.end() ? def : it->second;
}

double Args::num(const std::string& n, double def) {
    const std::string s = str(n);
    if (s.empty()) return def;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (!end || *end) {
        std::fprintf(stderr, "bad number for --%s: %s\n", n.c_str(), s.c_str());
        std::exit(2);
    }
    return v;
}

long Args::integer(const std::string& n, long def) {
    const std::string s = str(n);
    if (s.empty()) return def;
    long v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || end != s.data() + s.size()) {
        std::fprintf(stderr, "bad integer for --%s: %s\n", n.c_str(), s.c_str());
        std::exit(2);
    }
    return v;
}

std::vector<std::string> Args::unknown() const {
    std::vector<std::string> out;
    for (const auto& [k, v] : kv_)
        if (!used_.count(k)) out.push_back("--" + k);
    for (const auto& f : flags_)
        if (!used_.count(f)) out.push_back("--" + f);
    return out;
}

void set_tag(const char* tag) { g_tag = tag; }

void log(const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[%s %8.3f] %s\n", g_tag, double(mono_ns() - g_t0) / 1e9, msg);
}

void install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

#if defined(__linux__)
std::string pin_cpu(int cpu) {
    if (cpu < 0 || cpu >= CPU_SETSIZE) return "cpu index out of range";
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof set, &set) != 0) return std::strerror(errno);
    return {};
}

std::string set_fifo(int prio) {
    sched_param sp{};
    sp.sched_priority = prio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) return std::strerror(errno);
    return {};
}
#else
// CPU affinity and SCHED_FIFO are the Jetson's PREEMPT_RT tools; on other
// hosts (a developer's Mac) the apps run unpinned at normal priority.
std::string pin_cpu(int) { return "CPU pinning needs Linux"; }
std::string set_fifo(int) { return "SCHED_FIFO needs Linux"; }
#endif

void apply_rt(Args& a) {
    const long cpu = a.integer("cpu", -1);
    const long prio = a.integer("rt", 0);
    if (cpu >= 0) {
        const std::string e = pin_cpu(int(cpu));
        if (e.empty()) log("pinned to cpu %ld", cpu);
        else log("WARN pin cpu %ld failed: %s", cpu, e.c_str());
    }
    if (prio > 0) {
        const std::string e = set_fifo(int(prio));
        if (e.empty()) log("SCHED_FIFO priority %ld", prio);
        else log("WARN SCHED_FIFO %ld failed: %s (needs CAP_SYS_NICE or root)", prio, e.c_str());
    }
}

}  // namespace jrt::app
