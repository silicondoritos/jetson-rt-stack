// =============================================================================
// jrt/app.hpp   shared plumbing for the apps: args, logging, signals, RT
// =============================================================================
// Args  : "--key value" / "--flag" parsing with typed getters and an
//         unknown-option check, so a typo fails loudly instead of silently
//         running with defaults.
// log   : one stderr line per event, prefixed with the app tag and seconds
//         since start (monotonic), so interleaved logs from several processes
//         in one terminal stay readable.
// RT    : optional CPU pinning + SCHED_FIFO. On a jetson-rt-stack image the
//         PREEMPT_RT kernel isolates CPUs for exactly this; see docs/JRT_TOOLKIT.md.
// =============================================================================
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace jrt::app {

class Args {
   public:
    Args(int argc, char** argv);
    bool flag(const std::string& name);
    std::string str(const std::string& name, const std::string& def = "");
    double num(const std::string& name, double def);
    long integer(const std::string& name, long def);
    bool has(const std::string& name) const { return kv_.count(name) || flags_.count(name); }
    // Call after all getters: returns the options that no getter asked for.
    std::vector<std::string> unknown() const;
    bool help() const { return help_; }

   private:
    std::map<std::string, std::string> kv_;
    std::set<std::string> flags_;
    std::set<std::string> used_;
    bool help_ = false;
};

void set_tag(const char* tag);
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

extern std::atomic<bool> g_stop;
void install_signal_handlers();  // SIGINT/SIGTERM -> g_stop; SIGPIPE ignored

// Returns "" on success, otherwise a human-readable reason.
std::string pin_cpu(int cpu);
std::string set_fifo(int prio);
// Apply --cpu N / --rt PRIO if present, logging the outcome.
void apply_rt(Args& a);

}  // namespace jrt::app
