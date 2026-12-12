// Native socket handle type, without pulling in platform headers (PL-01).
#ifndef PULSE_NATIVE_HANDLE_H
#define PULSE_NATIVE_HANDLE_H

#include "pulsenet/config.h"

#include <cstdint>

namespace pulse {

#if defined(PULSE_PLATFORM_WINDOWS)
// SOCKET is UINT_PTR; INVALID_SOCKET is ~0.
typedef std::uintptr_t NativeHandle;
const NativeHandle kInvalidHandle = ~static_cast<NativeHandle>(0);
#else
typedef int NativeHandle;
const NativeHandle kInvalidHandle = -1;
#endif

} // namespace pulse

#endif // PULSE_NATIVE_HANDLE_H
