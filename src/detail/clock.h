// Monotonic time in nanoseconds, the single time base of the event loop.
// std::chrono::steady_clock reads CLOCK_MONOTONIC on Linux (libstdc++ and
// libc++), which the epoll backend relies on to arm its timerfd (TM-04).
#pragma once

#include <chrono>
#include <cstdint>
#include <limits>

namespace pulse {
namespace detail {

typedef std::int64_t Nanos;

const Nanos kNoDeadline = std::numeric_limits<Nanos>::max();

inline Nanos nowNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// time + delta, treating negative deltas as zero and saturating at kNoDeadline.
inline Nanos addClamped(Nanos time, Nanos delta) noexcept {
    if (delta <= 0) return time;
    if (time > kNoDeadline - delta) return kNoDeadline;
    return time + delta;
}

} // namespace detail
} // namespace pulse
