// pulse::EventLoopThread and pulse::EventLoopThreadPool (CC-03).
//
// An EventLoopThread is a thread that owns one EventManager and runs it
// until stopped. An EventLoopThreadPool starts N of them and hands out their
// loops round robin, for example to a TcpServer that spreads accepted
// connections across threads (TS-07).
//
//   pulse::EventManager loop;                    // main thread: accepts
//   pulse::EventLoopThreadPool pool(loop, 4);    // 4 I/O threads
//   pool.start();
//   pulse::TcpServer server(loop, endpoint);
//   server.setLoopPool(pool);                    // connections go to the pool
//   server.start();
//   loop.run();
//
// Lifetime: a loop handed out by the pool lives until the pool stops. Stop or
// destroy the pool only after every handle created on its loops (servers that
// use it included) is gone.
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/function.h"

#include <cstddef>
#include <vector>

namespace pulse {

class EventLoopThread {
public:
    // Runs on the new thread, on its loop, before start() returns: the place
    // to create servers, timers and sockets that belong to that loop.
    typedef Function<void(EventManager&)> InitCallback;

    PULSE_API explicit EventLoopThread(const EventManagerOptions& options = EventManagerOptions());
    // Stops the loop and joins the thread.
    PULSE_API ~EventLoopThread();

    EventLoopThread(const EventLoopThread&) = delete;
    EventLoopThread& operator=(const EventLoopThread&) = delete;

    // Start the thread and wait until its loop exists and `init` has run.
    // Returns the loop. Calling start() again returns the running loop.
    PULSE_API EventManager& start(InitCallback init = InitCallback());
    // Stop the loop and join the thread. Handles still registered on the loop
    // are closed by its destructor (CC-11). Never call from the thread itself.
    PULSE_API void stop();

    // The running loop, or nullptr before start() and after stop().
    PULSE_API EventManager* loop() const noexcept;

private:
    struct Impl;
    Impl* impl_;
};

class EventLoopThreadPool {
public:
    typedef EventLoopThread::InitCallback InitCallback;

    // `base` is returned by next() when the pool has no threads, so a
    // pool of 0 keeps everything on the base loop.
    PULSE_API EventLoopThreadPool(EventManager& base, std::size_t threads,
                                  const EventManagerOptions& options = EventManagerOptions());
    PULSE_API ~EventLoopThreadPool();

    EventLoopThreadPool(const EventLoopThreadPool&) = delete;
    EventLoopThreadPool& operator=(const EventLoopThreadPool&) = delete;

    // Start every thread; `init` runs once on each new loop. Returns when
    // all of them are running. A second call does nothing.
    PULSE_API void start(InitCallback init = InitCallback());
    // Stop and join every thread.
    PULSE_API void stop();

    // The next loop, round robin; the base loop if the pool has no threads
    // or is not started. Safe to call from any thread.
    PULSE_API EventManager& next() noexcept;
    // Loop `index` (0 <= index < size()).
    PULSE_API EventManager& at(std::size_t index) const;
    // Every pool loop; empty when not started.
    PULSE_API std::vector<EventManager*> loops() const;
    // Number of threads (0 means everything runs on the base loop).
    PULSE_API std::size_t size() const noexcept;
    PULSE_API bool started() const noexcept;
    PULSE_API EventManager& base() const noexcept;

private:
    struct Impl;
    Impl* impl_;
};

} // namespace pulse
