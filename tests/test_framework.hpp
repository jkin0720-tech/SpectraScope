// 极简单测框架：不引第三方依赖，失败即打印并计入总数。
#pragma once

#include <cmath>
#include <cstdio>
#include <string>

namespace ss_test {

inline int& failures() {
    static int n = 0;
    return n;
}
inline int& checks() {
    static int n = 0;
    return n;
}

inline void check(bool cond, const char* expr, const char* file, int line,
                  const char* note = nullptr) {
    ++checks();
    if (!cond) {
        ++failures();
        std::printf("  FAIL %s:%d  %s%s%s\n", file, line, expr, note ? "  -- " : "",
                    note ? note : "");
    }
}

inline void near(double a, double b, double tol, const char* expr, const char* file, int line) {
    ++checks();
    if (std::fabs(a - b) > tol) {
        ++failures();
        std::printf("  FAIL %s:%d  %s  (got %.9g, want %.9g, tol %g)\n", file, line, expr, a, b,
                    tol);
    }
}

inline int summary(const char* suite) {
    std::printf("%s: %d checks, %d failed\n", suite, checks(), failures());
    return failures() == 0 ? 0 : 1;
}

}  // namespace ss_test

#define CHECK(cond) ::ss_test::check((cond), #cond, __FILE__, __LINE__)
#define CHECK_MSG(cond, msg) ::ss_test::check((cond), #cond, __FILE__, __LINE__, msg)
#define CHECK_NEAR(a, b, tol) ::ss_test::near((a), (b), (tol), #a " ~= " #b, __FILE__, __LINE__)
