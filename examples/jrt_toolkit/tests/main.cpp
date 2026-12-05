#include <chrono>
#include <cstdio>
#include <cstring>

#include "jrt_test.hpp"

int main(int argc, char** argv) {
    // Library code logs to stderr; line-buffer stdout so the two don't interleave mid-line under ctest.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (const auto& c : jrttest::registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        const int before = jrttest::failures();
        const auto start = std::chrono::steady_clock::now();
        c.fn();
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        ++ran;
        // Only slow tests get a time, so a slow CI runner shows where it spends it.
        if (s >= 1.0) std::printf("%s %s  (%.1f s)\n", jrttest::failures() == before ? "  ok  " : "  FAIL", c.name, s);
        else std::printf("%s %s\n", jrttest::failures() == before ? "  ok  " : "  FAIL", c.name);
    }
    const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("\n%d tests, %d checks, %d failures, %.1f s\n", ran, jrttest::checks(), jrttest::failures(), total);
    return jrttest::failures() ? 1 : 0;
}
