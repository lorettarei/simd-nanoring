#pragma once
// Minimal dependency-free test harness.
//   TEST(name) { CHECK(cond); CHECK_EQ(a, b); }
//   int main(int argc, char** argv) { return run_tests(argc, argv); }
// Filter: ./test_x <substring>  runs only tests whose name contains it.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace t {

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

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

[[noreturn]] inline void fail(const char* file, int line, const std::string& msg) {
    std::fprintf(stderr, "  FAIL %s:%d: %s\n", file, line, msg.c_str());
    throw 1;
}

}  // namespace t

#define TEST(name)                                              \
    static void test_##name();                                  \
    static t::Registrar reg_##name(#name, test_##name);         \
    static void test_##name()

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) t::fail(__FILE__, __LINE__, "CHECK(" #cond ")");     \
    } while (0)

#define CHECK_EQ(a, b)                                                    \
    do {                                                                  \
        auto va_ = (a);                                                   \
        auto vb_ = (b);                                                   \
        if (!(va_ == vb_)) {                                              \
            std::ostringstream os_;                                       \
            os_ << #a " == " #b " (" << va_ << " vs " << vb_ << ")";      \
            t::fail(__FILE__, __LINE__, os_.str());                       \
        }                                                                 \
    } while (0)

// Fail with a formatted message (for differential mismatches).
#define FAIL_MSG(msg)                                                     \
    do {                                                                  \
        std::ostringstream os_;                                           \
        os_ << msg;                                                       \
        t::fail(__FILE__, __LINE__, os_.str());                           \
    } while (0)

inline int run_tests(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    for (auto& c : t::registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        ran++;
        std::printf("[ RUN  ] %s\n", c.name);
        std::fflush(stdout);
        try {
            c.fn();
            std::printf("[  OK  ] %s\n", c.name);
        } catch (...) {
            t::failures()++;
            std::printf("[ FAIL ] %s\n", c.name);
        }
        std::fflush(stdout);
    }
    std::printf("%d test(s), %d failure(s)\n", ran, t::failures());
    return t::failures() == 0 && ran > 0 ? 0 : 1;
}
