// Runs every registered test. Exit code is non-zero if any test fails.

#include <cstdio>
#include <exception>

#include "test_framework.hpp"

int main() {
    int failed = 0;
    for (const auto& test : tg::test::registry()) {
        try {
            test.function();
            std::printf("PASS  %s\n", test.name);
        } catch (const std::exception& error) {
            ++failed;
            std::printf("FAIL  %s\n      %s\n", test.name, error.what());
        }
    }
    std::printf("%zu tests, %d failed\n", tg::test::registry().size(), failed);
    return failed == 0 ? 0 : 1;
}
