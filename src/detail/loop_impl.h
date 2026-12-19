// EventManager internals, shared by event_manager.cpp, timer.cpp and
// io_watcher.cpp. Not installed.
#pragma once

#include "pulsenet/event_manager.h"
#include "pulsenet/io_watcher.h"
#include "pulsenet/timer.h"

#include "detail/buffer_cache.h"
#include "detail/clock.h"
#include "detail/poller.h"
#include "detail/task_queue.h"
#include "detail/timer_queue.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <exception>
#include <memory>
#include <system_error>
#include <thread>
#include <vector>

// Thread-affinity check (CC-01): active in debug builds only.
#define PULSE_ASSERT_LOOP_THREAD(impl) assert((impl).threadId == std::this_thread::get_id())

namespace pulse {

namespace detail {
// Throws std::system_error, or prints and aborts when exceptions are off.
[[noreturn]] void fail(std::error_code ec, const char* what);

// Something that owns sockets on a loop (connection, server, client, UDP
// socket). When the EventManager is destroyed first, each resource is
// closed through onLoopDestroyed() before watchers and timers are detached
// (CC-11). A resource may destroy itself or others inside that call.
class LoopResource {
public:
    LoopResource() : prevResource_(nullptr), nextResource_(nullptr), linked_(false) {}
    virtual void onLoopDestroyed() = 0;

protected:
    virtual ~LoopResource() {}

private:
    friend struct pulse::EventManager::Impl;
    LoopResource* prevResource_;
    LoopResource* nextResource_;
    bool linked_;
};
} // namespace detail

struct EventManager::Impl {
    Impl(EventManager* owner, const EventManagerOptions& options);

    EventManager* owner;
    EventManagerOptions options;
    std::thread::id threadId;
    std::unique_ptr<detail::Poller> poller;

    // I/O dispatch state. While a batch is dispatched, stopping a watcher
    // clears its remaining events in the batch (EM-10).
    std::vector<detail::PollEvent> events;
    detail::PollEvent* dispatchEvents;
    int dispatchCount;
    int dispatchIndex;
    IoWatcher* currentWatcher;    // watcher whose callback is running
    bool currentWatcherDestroyed; // ...and it was destroyed inside it

    detail::TimerQueue timers;
    std::vector<detail::TimerQueue::Expired> expired;

    detail::BufferCache buffers; // shared by this loop's TCP connections (PF-08)

    bool running;     // inside run()
    bool inIteration; // inside runIteration()

    IoWatcher* watchers; // every IoWatcher bound to this loop
    std::size_t activeWatchers;
    Timer* ownedTimers; // every pulse::Timer bound to this loop
    detail::LoopResource* resources;

    Function<void(std::exception_ptr)> exceptionHandler;

    // Cross-thread tasks (PF-04): producers push, then count, then raise
    // wakePending; only the producer that raises it writes the wake-up.
    // Everything other threads write is kept together here, a cache line
    // away from the loop's own data (PF-09).
    detail::TaskQueue tasks;
    std::atomic<std::size_t> pendingTasks;
    std::atomic<bool> wakePending;
    std::atomic<bool> stopRequested;
    char pad[64];

    // One loop iteration: wait (until `limit` at most), then I/O, timers,
    // tasks (EM-09). Returns true if any callback ran.
    bool runIteration(detail::Nanos limit);
    void dispatchIo(int count);
    bool expireTimers(detail::Nanos now);
    bool runTasks();
    bool hasWork() const;

    template <class F> void guarded(F&& f) {
#if PULSE_HAS_EXCEPTIONS
        try {
            f();
        } catch (...) {
            handleException(std::current_exception());
        }
#else
        f();
#endif
    }
    void handleException(const std::exception_ptr& ep);

    // Watchers
    void linkWatcher(IoWatcher* w);
    void unlinkWatcher(IoWatcher* w);
    void forgetPendingEvents(void* context);
    void detachAll();

    // Sockets owned by the networking classes
    void linkResource(detail::LoopResource* r);
    void unlinkResource(detail::LoopResource* r);
    void closeResources();

    // Owned timers
    void linkTimer(Timer* t);
    void unlinkTimer(Timer* t);

    // Detached timers (runAfter / runEvery) via TimerHandle
    std::uint32_t createTimer(detail::Nanos interval, Task callback, bool periodic, bool fixedRate);
    bool timerActive(std::uint32_t index, std::uint32_t generation) const;
    bool timerCancel(std::uint32_t index, std::uint32_t generation);
    bool timerRestart(std::uint32_t index, std::uint32_t generation, bool newInterval, detail::Nanos interval);
};

namespace detail {
struct LoopAccess {
    static EventManager::Impl& impl(EventManager& loop) { return *loop.impl_; }
};
} // namespace detail

} // namespace pulse
