// Minimal self-contained test framework shared by all test files (no third-party
// dependency, so the same test binary runs on Linux and on the QNX target).

#pragma once

#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

namespace tg::test {

struct TestCase {
    const char* name;
    void (*function)();
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, void (*function)()) { registry().push_back({name, function}); }
};

#define TG_TEST(name)                                           \
    void name();                                                \
    const ::tg::test::Registrar name##_registrar{#name, &name}; \
    void name()

#define TG_CHECK(condition)                                                                   \
    do {                                                                                      \
        if (!(condition)) {                                                                   \
            throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + \
                                     ": check failed: " #condition);                          \
        }                                                                                     \
    } while (false)

template <typename Function>
inline bool throws(Function&& function) {
    try {
        function();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

}  // namespace tg::test
