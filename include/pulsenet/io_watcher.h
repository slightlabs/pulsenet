// pulse::IoWatcher: readiness callbacks for a raw descriptor (EM-07, EM-08).
//
// Use it for pipes, signalfd, serial ports and other descriptors on POSIX;
// on Windows only sockets can be watched. Readiness is level-triggered (the
// callback keeps firing while the condition holds) unless EdgeTriggered is set. Error and Hangup are
// always reported, whatever was requested.
//
// The watcher may be stopped or destroyed inside any callback, including its
// own (EM-10). It does not own or close the descriptor.
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/function.h"
#include "pulsenet/native_handle.h"

#include <system_error>

namespace pulse {

struct IoEvents {
    enum : unsigned {
        Readable = 1u << 0,
        Writable = 1u << 1,
        Error = 1u << 2,
        Hangup = 1u << 3,
        // Interest-only: report each change of readiness once instead of
        // while it lasts (edge-triggered). Read or write until the call
        // would block, or the next event may never come.
        EdgeTriggered = 1u << 16,
    };
};

class IoWatcher {
public:
    typedef Function<void(unsigned events)> Callback;

    PULSE_API explicit IoWatcher(EventManager& loop);
    PULSE_API ~IoWatcher();

    IoWatcher(const IoWatcher&) = delete;
    IoWatcher& operator=(const IoWatcher&) = delete;

    // Start watching `handle` for `events` (IoEvents bits). Fails if already
    // started, or with the backend's error.
    PULSE_API std::error_code start(NativeHandle handle, unsigned events, Callback callback);
    PULSE_API std::error_code modify(unsigned events);
    PULSE_API void stop() noexcept;
    // With EdgeTriggered: call after a read or write would block (or came
    // back short), passing the direction(s). Required on Windows, where
    // readiness is re-armed explicitly; costs nothing elsewhere.
    PULSE_API void rearm(unsigned events) noexcept;

    bool active() const noexcept { return active_; }
    NativeHandle handle() const noexcept { return handle_; }
    unsigned events() const noexcept { return events_; }

private:
    friend struct EventManager::Impl;

    EventManager* loop_; // nullptr once the EventManager is destroyed
    NativeHandle handle_;
    unsigned events_;
    bool active_;
    Callback callback_;
    Callback pendingCallback_; // set by start() while callback_ is running
    bool hasPendingCallback_;
    IoWatcher* prev_;
    IoWatcher* next_;
};

} // namespace pulse
