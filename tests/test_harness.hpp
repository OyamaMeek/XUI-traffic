#pragma once

// Minimal dependency-free test runner. Each test executable links against
// this header and provides TEST_CASE(...) blocks plus a TEST_MAIN().

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace test {

struct TestFailure : std::runtime_error {
    TestFailure(const std::string& file, int line, const std::string& expr)
        : std::runtime_error(file + ":" + std::to_string(line) + " CHECK failed: " + expr) {}
};

struct Registry {
    std::vector<std::pair<std::string, std::function<void()>>> tests;

    static Registry& get() {
        static Registry r;
        return r;
    }
    void add(const std::string& name, std::function<void()> fn) {
        tests.emplace_back(name, std::move(fn));
    }
};

}  // namespace test

#define TEST_CASE(name)                                        \
    static void test_impl_##name();                            \
    static bool test_reg_##name = [] {                         \
        test::Registry::get().add(#name, &test_impl_##name);   \
        return true;                                           \
    }();                                                       \
    static void test_impl_##name()

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            throw test::TestFailure(__FILE__, __LINE__, #cond);        \
        }                                                              \
    } while (0)

#define CHECK_THROWS_AS(expr, ExType)                                   \
    do {                                                                \
        bool _thrown = false;                                           \
        try {                                                           \
            (void)(expr);                                               \
        } catch (const ExType&) {                                       \
            _thrown = true;                                             \
        }                                                               \
        if (!_thrown) {                                                 \
            throw test::TestFailure(__FILE__, __LINE__,                 \
                                    "expected " #ExType " from: " #expr); \
        }                                                               \
    } while (0)

#define TEST_MAIN()                                                      \
    int main() {                                                         \
        int failed = 0;                                                  \
        for (auto& _tc : test::Registry::get().tests) {                  \
            try {                                                        \
                _tc.second();                                            \
                std::printf("PASS  %s\n", _tc.first.c_str());            \
            } catch (const std::exception& _e) {                         \
                ++failed;                                                \
                std::printf("FAIL  %s  ->  %s\n", _tc.first.c_str(),     \
                            _e.what());                                  \
            }                                                            \
        }                                                                \
        std::size_t total = test::Registry::get().tests.size();          \
        std::printf("%zu/%zu tests passed\n", total - failed, total);    \
        return failed == 0 ? 0 : 1;                                      \
    }
