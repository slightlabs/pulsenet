// Pulse version. This file is the single source of the version number:
// the Makefile and conanfile.py both read it.
#ifndef PULSE_VERSION_H
#define PULSE_VERSION_H

#include "pulsenet/config.h"

#define PULSE_VERSION_MAJOR 0
#define PULSE_VERSION_MINOR 1
#define PULSE_VERSION_PATCH 0
#define PULSE_VERSION_STRING "0.1.0"

namespace pulse {

// Version of the compiled library, which may differ from the header version
// when an application is linked against a different build.
PULSE_API const char* version() noexcept;

} // namespace pulse

#endif // PULSE_VERSION_H
