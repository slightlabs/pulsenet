// pulse::Timer: an owned, restartable timer (TM-01 .. TM-03).
//
// Unlike the TimerHandle returned by EventManager::runAfter(), a Timer owns
// its slot: it can be restarted after it fires, and destroying it cancels it.
// It may be destroyed or restarted inside its own callback.
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/event_manager.h"

#include <chrono>
#include <cstdint>

namespace pulse {

class Timer {
public:
    PULSE_API explicit Timer(EventManager& loop);
    PULSE_API ~Timer();

    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

    // Fire once after `delay`, replacing any previous schedule and callback.
    PULSE_API void startAfter(std::chrono::nanoseconds delay, Task callback);
    // Fire every `interval`, replacing any previous schedule and callback.
    PULSE_API void startEvery(std::chrono::nanoseconds interval, Task callback,
                              TimerMode mode = TimerMode::FixedDelay);

    PULSE_API bool cancel() noexcept;
    // Re-arm from now with the last delay or interval; false if never started.
    PULSE_API bool restart() noexcept;
    PULSE_API bool reschedule(std::chrono::nanoseconds interval) noexcept;
    PULSE_API bool active() const noexcept;

private:
    friend struct EventManager::Impl;

    EventManager* loop_; // nullptr once the EventManager is destroyed
    std::uint32_t index_;
    bool started_;
    Timer* prev_;
    Timer* next_;
};

} // namespace pulse
