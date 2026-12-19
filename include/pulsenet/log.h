// Logging hooks (CC-13).
//
// The library says nothing unless you install a sink. A sink receives
// records at or above the level you choose; it is called on whatever
// thread logs (each loop's own), possibly on several at once, so it must
// be thread-safe. A sink that blocks (a full pipe, a slow disk) holds up
// the loop that logged: wrap it in asyncLogSink(). Checking a disabled level costs one relaxed atomic load.
//
//   pulse::setLogSink(pulse::stderrLogSink(), pulse::LogLevel::Info);
//
//   pulse::setLogSink([](const pulse::LogRecord& r) {     // your own logger
//       myLogger.write(r.level, r.component, std::string(r.message, r.length));
//   }, pulse::LogLevel::Debug);
//
// What is logged, by level:
//   Error  event backend failures, exceptions escaping callbacks (CC-08)
//   Warn   accept errors (EMFILE, connection limit), UDP send errors,
//          malformed frames
//   Info   servers starting and stopping, connect failures and reconnect
//          back-off
//   Debug  connections opened and closed (with the reason), hand-off to
//          pool loops, idle timeouts, loop threads starting and stopping
//   Trace  every read and write with its size (very verbose)
//
// Build the library with -DPULSE_NO_LOGGING to compile all of it out.
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/function.h"

#include <cstddef>

namespace pulse {

enum class LogLevel { Trace, Debug, Info, Warn, Error, Off };

struct LogRecord {
    LogLevel level;
    const char* component; // "loop", "tcp", "server", "client", "udp", "codec", "pool"
    const char* message;   // not NUL-terminated beyond `length`; valid only during the call
    std::size_t length;
};

typedef Function<void(const LogRecord&)> LogSink;

// Install `sink` for records at `minLevel` or above, replacing any sink.
// An empty sink, or LogLevel::Off, turns logging off. Any thread.
PULSE_API void setLogSink(LogSink sink, LogLevel minLevel = LogLevel::Info);
// Change the level of the installed sink. Any thread.
PULSE_API void setLogLevel(LogLevel minLevel) noexcept;
PULSE_API LogLevel logLevel() noexcept;
PULSE_API bool logEnabled(LogLevel level) noexcept;

// A sink that writes one line per record to stderr:
//   pulse [warn] server: accept failed: Too many open files
PULSE_API LogSink stderrLogSink();

// Wrap `sink` so that it runs on a thread of its own and can never hold up
// an event loop. Up to `capacity` records wait for it; beyond that new ones
// are dropped, and one record saying how many takes their place. `sink` is called from that one thread only. Replacing
// the returned sink waits until the records still queued are delivered; do so (with an empty sink) before the process
// exits, or the last records are lost.
//
//   pulse::setLogSink(pulse::asyncLogSink(pulse::stderrLogSink()), pulse::LogLevel::Info);
PULSE_API LogSink asyncLogSink(LogSink sink, std::size_t capacity = 1024);

// "trace", "debug", "info", "warn", "error" or "off".
PULSE_API const char* logLevelName(LogLevel level) noexcept;

// Log through the installed sink, printf style. For code built on Pulse
// that wants its records next to the library's; cheap when disabled.
PULSE_API void logf(LogLevel level, const char* component, const char* format, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

} // namespace pulse
