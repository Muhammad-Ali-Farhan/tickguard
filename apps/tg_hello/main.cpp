// tg_hello: prints the build environment so every target can be checked at a glance.
#include <cstdio>
#include <version>

namespace {

const char* os_name() {
#if defined(__QNX__)
    return "QNX";
#elif defined(__linux__)
    return "Linux";
#else
    return "unknown";
#endif
}

const char* arch_name() {
#if defined(__x86_64__)
    return "x86_64";
#elif defined(__aarch64__)
    return "aarch64";
#else
    return "unknown";
#endif
}

const char* stdlib_name() {
#if defined(_LIBCPP_VERSION)
    return "libc++";
#elif defined(__GLIBCXX__)
    return "libstdc++";
#else
    return "unknown";
#endif
}

}  // namespace

int main() {
    std::printf("tickguard hello: os=%s arch=%s stdlib=%s cplusplus=%ld\n",
                os_name(), arch_name(), stdlib_name(), static_cast<long>(__cplusplus));
    return 0;
}
