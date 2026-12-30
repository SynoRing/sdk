// SPDX-License-Identifier: Apache-2.0
//
// A deliberately tiny test harness: no dependencies, nothing to download.
//
//   TEST(suite, name) { CHECK(...); CHECK_EQ(a, b); CHECK_THROWS(expr, Type); }
//
// A failed check throws and ends that test. The runner takes optional suite
// names (or suite.name) as arguments and exits non-zero if anything failed.
#pragma once

#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace harness {

struct Failure : std::exception {
    explicit Failure(std::string text) : text_(std::move(text)) {}
    const char* what() const noexcept override { return text_.c_str(); }
    std::string text_;
};

struct Case {
    const char* suite;
    const char* name;
    void (*fn)();
};

inline std::vector<Case>& registry() {
    static std::vector<Case> cases;
    return cases;
}

struct Registrar {
    Registrar(const char* suite, const char* name, void (*fn)()) {
        registry().push_back({suite, name, fn});
    }
};

[[noreturn]] inline void fail(const char* file, int line, const std::string& message) {
    std::ostringstream os;
    os << file << ":" << line << ": " << message;
    throw Failure(os.str());
}

template <typename T, typename = void>
struct Printable : std::false_type {};
template <typename T>
struct Printable<T, std::void_t<decltype(std::declval<std::ostream&>() << std::declval<const T&>())>>
    : std::true_type {};

template <typename T>
std::string show(const T& value) {
    if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(value));
    } else if constexpr (Printable<T>::value) {
        std::ostringstream os;
        os.precision(17);
        os << value;
        return os.str();
    } else {
        return "<value>";
    }
}

template <typename A, typename B>
void check_eq(const A& a, const B& b, const char* a_text, const char* b_text, const char* file,
              int line) {
    if (!(a == b)) {
        fail(file, line,
             std::string("CHECK_EQ(") + a_text + ", " + b_text + "): " + show(a) + " != " +
                 show(b));
    }
}

inline void check_near(double a, double b, double eps, const char* a_text, const char* b_text,
                       const char* file, int line) {
    if (!(std::fabs(a - b) <= eps)) {
        fail(file, line,
             std::string("CHECK_NEAR(") + a_text + ", " + b_text + "): " + show(a) + " vs " +
                 show(b) + " (tolerance " + show(eps) + ")");
    }
}

/// Poll `predicate` until it holds or `timeout_s` passes.
inline bool wait_until(const std::function<bool()>& predicate, double timeout_s = 3.0) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_s);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return predicate();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

inline int run(int argc, char** argv) {
    std::vector<std::string> filters;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--list") {
            for (const Case& c : registry()) {
                std::printf("%s.%s\n", c.suite, c.name);
            }
            return 0;
        }
        filters.push_back(arg);
    }
    int ran = 0;
    int failed = 0;
    for (const Case& c : registry()) {
        const std::string full = std::string(c.suite) + "." + c.name;
        bool selected = filters.empty();
        for (const std::string& f : filters) {
            selected = selected || f == c.suite || f == full;
        }
        if (!selected) {
            continue;
        }
        ++ran;
        try {
            c.fn();
            std::printf("[  ok  ] %s\n", full.c_str());
        } catch (const Failure& e) {
            ++failed;
            std::printf("[ FAIL ] %s\n         %s\n", full.c_str(), e.what());
        } catch (const std::exception& e) {
            ++failed;
            std::printf("[ FAIL ] %s\n         unexpected exception: %s\n", full.c_str(),
                        e.what());
        } catch (...) {
            ++failed;
            std::printf("[ FAIL ] %s\n         unexpected non-standard exception\n",
                        full.c_str());
        }
        std::fflush(stdout);
    }
    std::printf("%d test(s) run, %d failed\n", ran, failed);
    if (ran == 0) {
        std::printf("no test matched the given filter\n");
        return 1;
    }
    return failed == 0 ? 0 : 1;
}

}  // namespace harness

#define TEST(suite, name)                                                               \
    static void test_##suite##_##name();                                                \
    static ::harness::Registrar registrar_##suite##_##name(#suite, #name,               \
                                                           &test_##suite##_##name);     \
    static void test_##suite##_##name()

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            ::harness::fail(__FILE__, __LINE__, "CHECK(" #condition ")");    \
        }                                                                    \
    } while (false)

#define CHECK_EQ(a, b) ::harness::check_eq((a), (b), #a, #b, __FILE__, __LINE__)

#define CHECK_NEAR(a, b, eps) \
    ::harness::check_near(static_cast<double>(a), static_cast<double>(b), (eps), #a, #b, __FILE__, __LINE__)

#define CHECK_THROWS(expression, Type)                                                   \
    do {                                                                                 \
        bool caught_expected = false;                                                    \
        try {                                                                            \
            (void)(expression);                                                          \
        } catch (const Type&) {                                                          \
            caught_expected = true;                                                      \
        } catch (const std::exception& unexpected) {                                     \
            ::harness::fail(__FILE__, __LINE__,                                          \
                            std::string("CHECK_THROWS(" #expression ", " #Type           \
                                        "): threw something else: ") +                   \
                                unexpected.what());                                      \
        }                                                                                \
        if (!caught_expected) {                                                          \
            ::harness::fail(__FILE__, __LINE__,                                          \
                            "CHECK_THROWS(" #expression ", " #Type "): nothing thrown"); \
        }                                                                                \
    } while (false)
