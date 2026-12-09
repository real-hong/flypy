#pragma once

#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace flypy::test {

struct TestFailure : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct TestCase {
    std::string suite;
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

inline int& current_test_failures() {
    static int fails = 0;
    return fails;
}

struct Registrar {
    Registrar(const char* suite, const char* name, std::function<void()> fn) {
        registry().push_back(TestCase{suite, name, std::move(fn)});
    }
};

template <typename T>
std::string stringify_val(const T& v) {
    if constexpr (std::is_pointer_v<T> &&
                  std::is_same_v<std::remove_cv_t<std::remove_pointer_t<T>>, char>) {
        if (v == nullptr) return "nullptr";
        return "\"" + std::string(v) + "\"";
    } else if constexpr (std::is_convertible_v<T, std::string_view>) {
        return "\"" + std::string(std::string_view(v)) + "\"";
    } else if constexpr (std::is_same_v<T, bool>) {
        return v ? "true" : "false";
    } else if constexpr (std::is_same_v<T, char>) {
        return std::string("'") + v + "'";
    } else if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(v));
    } else if constexpr (requires(std::ostream& os, const T& x) { os << x; }) {
        std::ostringstream oss;
        oss << v;
        return oss.str();
    } else {
        return "<unprintable>";
    }
}

inline void report_failure(const char* file, int line, const std::string& msg, bool fatal) {
    ++current_test_failures();
    std::cerr << "  [FAIL] " << file << ":" << line << ": " << msg << "\n";
    if (fatal) {
        throw TestFailure(msg);
    }
}

template <typename A, typename B, typename Cmp>
inline void eval_bin_cmp(const A& va, const B& vb, Cmp cmp,
                         const char* expr_a, const char* expr_b, const char* op_str,
                         const char* file, int line, bool fatal) {
    if (!cmp(va, vb)) {
        std::ostringstream oss;
        oss << "Expected (" << expr_a << " " << op_str << " " << expr_b << "), actual: "
            << stringify_val(va) << " vs " << stringify_val(vb);
        report_failure(file, line, oss.str(), fatal);
    }
}

} // namespace flypy::test

#define FLYPY_CONCAT_INNER(a, b) a##b
#define FLYPY_CONCAT(a, b) FLYPY_CONCAT_INNER(a, b)

#define FLYPY_TEST(Suite, Name)                                                                  \
    static void FLYPY_CONCAT(flypy_test_fn_, __LINE__)();                                        \
    static ::flypy::test::Registrar FLYPY_CONCAT(flypy_test_reg_, __LINE__)(                     \
        #Suite, #Name, &FLYPY_CONCAT(flypy_test_fn_, __LINE__));                                 \
    static void FLYPY_CONCAT(flypy_test_fn_, __LINE__)()

#define EXPECT_TRUE(cond)                                                                        \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            ::flypy::test::report_failure(__FILE__, __LINE__,                                    \
                                          std::string("Expected true: ") + #cond, false);        \
        }                                                                                        \
    } while (0)

#define EXPECT_FALSE(cond)                                                                       \
    do {                                                                                         \
        if ((cond)) {                                                                            \
            ::flypy::test::report_failure(__FILE__, __LINE__,                                    \
                                          std::string("Expected false: ") + #cond, false);       \
        }                                                                                        \
    } while (0)

#define ASSERT_TRUE(cond)                                                                        \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            ::flypy::test::report_failure(__FILE__, __LINE__,                                    \
                                          std::string("Assertion failed: ") + #cond, true);      \
        }                                                                                        \
    } while (0)

#define ASSERT_FALSE(cond)                                                                       \
    do {                                                                                         \
        if ((cond)) {                                                                            \
            ::flypy::test::report_failure(__FILE__, __LINE__,                                    \
                                          std::string("Assertion failed (expected false): ") + #cond, true); \
        }                                                                                        \
    } while (0)

#define FLYPY_BIN_CMP(a, b, op, op_str, fatal)                                                   \
    ::flypy::test::eval_bin_cmp(                                                                 \
        (a), (b), [](const auto& _x, const auto& _y) { return _x op _y; },                       \
        #a, #b, op_str, __FILE__, __LINE__, fatal)

#define EXPECT_EQ(a, b) FLYPY_BIN_CMP(a, b, ==, "==", false)
#define EXPECT_NE(a, b) FLYPY_BIN_CMP(a, b, !=, "!=", false)
#define EXPECT_LT(a, b) FLYPY_BIN_CMP(a, b, <, "<", false)
#define EXPECT_LE(a, b) FLYPY_BIN_CMP(a, b, <=, "<=", false)
#define EXPECT_GT(a, b) FLYPY_BIN_CMP(a, b, >, ">", false)
#define EXPECT_GE(a, b) FLYPY_BIN_CMP(a, b, >=, ">=", false)

#define ASSERT_EQ(a, b) FLYPY_BIN_CMP(a, b, ==, "==", true)
#define ASSERT_NE(a, b) FLYPY_BIN_CMP(a, b, !=, "!=", true)
#define ASSERT_LT(a, b) FLYPY_BIN_CMP(a, b, <, "<", true)
#define ASSERT_LE(a, b) FLYPY_BIN_CMP(a, b, <=, "<=", true)
#define ASSERT_GT(a, b) FLYPY_BIN_CMP(a, b, >, ">", true)
#define ASSERT_GE(a, b) FLYPY_BIN_CMP(a, b, >=, ">=", true)
