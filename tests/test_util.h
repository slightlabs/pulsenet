#pragma once

#include "pulsenet/event_manager.h"

#include <chrono>
#include <system_error>

namespace testutil {

// doctest cannot print std::error_code, so assert on a plain bool.
inline bool ok(const std::error_code& ec) { return !ec; }

// Run the loop until pred() holds; false if `limit` passes first.
template <class Pred>
bool runUntil(pulse::EventManager& loop, Pred pred,
              std::chrono::milliseconds limit = std::chrono::milliseconds(3000)) {
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end) return false;
        loop.runOnce(std::chrono::milliseconds(10));
    }
    return true;
}

inline long long elapsedMs(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

} // namespace testutil
