// =============================================================================
// tests/jrt_test.hpp   minimal self-contained unit-test harness (no deps)
// =============================================================================
// Builds with nothing but a C++20 compiler: no GTest/Catch2 to fetch, so the
// tests run identically on the x86 dev box, in CI, and on the Jetson.
//   JRT_TEST(name) { CHECK(cond); CHECK_EQ(a, b); CHECK_NEAR(a, b, eps); }
// =============================================================================
#pragma once
#include <cmath>
#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace jrttest {

struct Case {
    const char* name;
    std::function<void()> fn;
};
inline std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}
inline int& failures() {
    static int f = 0;
    return f;
}
inline int& checks() {
    static int c = 0;
    return c;
}
struct Reg {
    Reg(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};
inline void fail(const char* file, int line, const std::string& what) {
    ++failures();
    std::printf("    FAIL %s:%d  %s\n", file, line, what.c_str());
}
template <class T>
std::string show(const T& v) {
    std::ostringstream os;
    os << v;
    return os.str();
}

}  // namespace jrttest

#define JRT_TEST(name)                                         \
    static void name();                                        \
    static ::jrttest::Reg jrt_reg_##name(#name, name);         \
    static void name()

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++::jrttest::checks();                                               \
        if (!(cond)) ::jrttest::fail(__FILE__, __LINE__, #cond);             \
    } while (0)

#define CHECK_EQ(a, b)                                                                   \
    do {                                                                                 \
        ++::jrttest::checks();                                                           \
        const auto ja_ = (a);                                                            \
        const auto jb_ = (b);                                                            \
        if (!(ja_ == jb_))                                                               \
            ::jrttest::fail(__FILE__, __LINE__,                                          \
                            std::string(#a " == " #b "  (") + ::jrttest::show(ja_) +     \
                                " vs " + ::jrttest::show(jb_) + ")");                    \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                          \
    do {                                                                               \
        ++::jrttest::checks();                                                         \
        const double ja_ = double(a), jb_ = double(b);                                 \
        if (!(std::fabs(ja_ - jb_) <= double(eps)))                                    \
            ::jrttest::fail(__FILE__, __LINE__,                                        \
                            std::string(#a " ~= " #b "  (") + std::to_string(ja_) +   \
                                " vs " + std::to_string(jb_) + ")");                   \
    } while (0)
