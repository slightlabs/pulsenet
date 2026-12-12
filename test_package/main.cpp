#include "pulsenet/pulsenet.h"

#include <cstdio>
#include <cstring>

int main() {
    std::printf("pulse %s\n", pulse::version());
    std::error_code ec = pulse::error::not_supported;
    bool ok = std::strcmp(pulse::version(), PULSE_VERSION_STRING) == 0 && ec == pulse::errc::not_supported;
    return ok ? 0 : 1;
}
