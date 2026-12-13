// EventManager: the per-thread reactor (EM-01 .. EM-14) and timer API
// (TM-01 .. TM-08).
//
// Every handle registered with an EventManager, and every callback it makes,
// belongs to the thread that created it (CC-01). Only post(), dispatch(),
// stop() and isInLoopThread() may be called from other threads (CC-02).
//
// Dispatch order within one loop iteration (EM-09):
//   1. I/O readiness callbacks   2. expired timers   3. posted tasks
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/function.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>

namespace pulse {

class EventManager;
class Timer;
class IoWatcher;

namespace detail {
struct LoopAccess; // library-internal access to EventManager::Impl
}

typedef Function<void()> Task;

// TM-02. FixedDelay: the next run is `interval` after the previous run.
// FixedRate: runs stay on the original schedule; after a stall the missed
// runs are caught up, one per loop iteration.
enum class TimerMode { FixedDelay, FixedRate };

// Non-owning reference to a timer created by runAfter() or runEvery().
// Destroying the handle does not cancel the timer. Use it only on the loop
// thread and only while its EventManager exists.
class TimerHandle {
public:
    TimerHandle() noexcept : loop_(nullptr), index_(0), generation_(0) {}

    // True while the timer is scheduled to fire again.
    PULSE_API bool active() const noexcept;
    // Stop the timer. Safe inside its own callback (TM-03). Returns false if
    // it had already finished or been cancelled.
    PULSE_API bool cancel() noexcept;
    // Re-arm from now with the current delay or interval. A one-shot timer
    // that has already fired cannot be restarted (use pulse::Timer for that).
    PULSE_API bool restart() noexcept;
    // Change the delay or interval and re-arm from now.
    PULSE_API bool reschedule(std::chrono::nanoseconds interval) noexcept;

private:
    friend class EventManager;
    TimerHandle(EventManager* loop, std::uint32_t index, std::uint32_t generation) noexcept
        : loop_(loop), index_(index), generation_(generation) {}

    EventManager* loop_;
    std::uint32_t index_;
    std::uint32_t generation_;
};

struct EventManagerOptions {
    EventManagerOptions() noexcept : maxEventsPerWait(256), exitWhenIdle(false), busyPoll(false) {}

    // Readiness events taken from the backend per wait (PF-02, EM-11).
    int maxEventsPerWait;
    // run() returns when no watchers, timers or tasks remain (EM-02).
    bool exitWhenIdle;
    // Never block in the backend: poll with a zero timeout (EM-14).
    bool busyPoll;
};

class EventManager {
public:
    // Binds to the calling thread. Throws std::system_error with
    // pulse::error::loop_already_exists if this thread already has one (EM-01).
    PULSE_API explicit EventManager(const EventManagerOptions& options = EventManagerOptions());
    // Pending tasks are discarded. Live TCP connections, servers, clients and
    // UDP sockets are closed first, each close callback firing once; then
    // watchers and timers are detached and become inactive (CC-11).
    PULSE_API ~EventManager();

    EventManager(const EventManager&) = delete;
    EventManager& operator=(const EventManager&) = delete;

    // The calling thread's EventManager, or nullptr.
    PULSE_API static EventManager* current() noexcept;

    // Dispatch events until stop() is called, or until idle when
    // EventManagerOptions::exitWhenIdle is set (EM-02). Must be called on
    // the loop thread and not from inside a callback.
    PULSE_API void run();

    // One iteration, waiting at most `timeout` for something to happen.
    // Returns true if any callback ran (EM-03).
    PULSE_API bool runOnce(std::chrono::nanoseconds timeout = std::chrono::nanoseconds(0));

    // Ask run() to return after the current iteration. Any thread (EM-04).
    PULSE_API void stop() noexcept;

    // Queue `task` to run on the loop thread, in FIFO order. Any thread (EM-05).
    PULSE_API void post(Task task);
    // Run `task` now if called on the loop thread, otherwise post() it (EM-06).
    PULSE_API void dispatch(Task task);

    PULSE_API bool isInLoopThread() const noexcept;

    // One-shot timer (TM-01, TM-08). A zero or negative delay fires on the
    // next timer phase.
    PULSE_API TimerHandle runAfter(std::chrono::nanoseconds delay, Task callback);
    // Periodic timer (TM-02, TM-08).
    PULSE_API TimerHandle runEvery(std::chrono::nanoseconds interval, Task callback,
                                   TimerMode mode = TimerMode::FixedDelay);

    // Receives exceptions that escape any callback (CC-08). Without a
    // handler, std::terminate() is called.
    PULSE_API void setUnhandledExceptionHandler(Function<void(std::exception_ptr)> handler);

    // Active watchers + scheduled timers + queued tasks.
    PULSE_API std::size_t activeHandles() const noexcept;

    // "epoll", "kqueue", "afd" or "poll".
    PULSE_API const char* backendName() const noexcept;

    struct Impl; // defined inside the library

private:
    friend class TimerHandle;
    friend class Timer;
    friend class IoWatcher;
    friend struct detail::LoopAccess;

    Impl* impl_;
};

} // namespace pulse
