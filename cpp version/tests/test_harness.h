// Minimal self-registering test harness (no external deps).
#pragma once
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace uni_test {
struct Case { const char* name; std::function<void()> fn; };
inline std::vector<Case>& registry() { static std::vector<Case> r; return r; }
inline int& failures() { static int f = 0; return f; }
struct Reg { Reg(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); } };
}  // namespace uni_test

#define UT_CAT2(a, b) a##b
#define UT_CAT(a, b) UT_CAT2(a, b)
#define TEST(name)                                                              \
    static void UT_CAT(test_fn_, name)();                                       \
    static uni_test::Reg UT_CAT(test_reg_, name)(#name, UT_CAT(test_fn_, name)); \
    static void UT_CAT(test_fn_, name)()
#define CHECK(cond)                                                                           \
    do { if (!(cond)) { std::printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
                        ++uni_test::failures(); } } while (0)
#define CHECK_NEAR(a, b, eps)                                                                 \
    do { double _a = (a), _b = (b); if (!(std::fabs(_a - _b) <= (eps))) {                     \
        std::printf("    FAIL %s:%d: %s ~= %s (%g vs %g)\n", __FILE__, __LINE__, #a, #b, _a, _b); \
        ++uni_test::failures(); } } while (0)
