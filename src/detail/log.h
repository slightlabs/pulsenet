// Internal logging macros. Not installed.
//
//   PULSE_LOG(Warn, "server", "accept failed: %s", ec.message().c_str());
//
// The arguments are evaluated only when the level is enabled. With
// PULSE_NO_LOGGING the macro compiles to nothing.
#pragma once

#include "pulsenet/log.h"

namespace pulse {
namespace detail {

void logText(LogLevel level, const char* component, const char* format, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

// True if a sink is installed (at any level): fatal errors go there
// instead of stderr.
bool haveLogSink();

} // namespace detail
} // namespace pulse

#if defined(PULSE_NO_LOGGING)
#  define PULSE_LOG(level, component, ...)                                                                             \
      do {                                                                                                             \
      } while (0)
#else
#  define PULSE_LOG(level, component, ...)                                                                             \
      do {                                                                                                             \
          if (::pulse::logEnabled(::pulse::LogLevel::level))                                                           \
              ::pulse::detail::logText(::pulse::LogLevel::level, component, __VA_ARGS__);                              \
      } while (0)
#endif
