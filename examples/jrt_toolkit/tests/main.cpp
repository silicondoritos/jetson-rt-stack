#include <cstring>

#include "jrt_test.hpp"

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    for (const auto& c : jrttest::registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        const int before = jrttest::failures();
        c.fn();
        ++ran;
        std::printf("%s %s\n", jrttest::failures() == before ? "  ok  " : "  FAIL", c.name);
    }
    std::printf("\n%d tests, %d checks, %d failures\n", ran, jrttest::checks(), jrttest::failures());
    return jrttest::failures() ? 1 : 0;
}
