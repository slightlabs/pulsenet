// Prints the library version and the readiness backend this build targets.
#include "pulsenet/pulsenet.h"

#include <cstdio>

int main() {
#if defined(PULSE_PLATFORM_LINUX)
    const char* backend = "epoll";
#elif defined(PULSE_PLATFORM_WINDOWS)
    const char* backend = "afd";
#else
    const char* backend = "kqueue";
#endif
    std::printf("pulse %s (backend: %s, C++ %ld)\n", pulse::version(), backend,
                static_cast<long>(PULSE_CPLUSPLUS));
    return 0;
}
