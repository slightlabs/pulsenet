// Internal backend interface (EM-12). Not installed; not part of the public API.
//
// One implementation per platform, selected at build time by the Makefile:
//   src/backend/epoll/   Linux
//   src/backend/kqueue/  macOS, FreeBSD
//   src/backend/afd/     Windows: AFD polling via an I/O completion port (PL-07..09)
//   src/backend/poll/    any POSIX system, with `make BACKEND=poll` (testing fallback)
//
// The interface is readiness-based on every platform, so connection code
// above it is shared. A Poller is owned by one EventManager and used only on
// that loop's thread, except wakeup(), which any thread may call.
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/native_handle.h"

#include "detail/clock.h"

#include <memory>
#include <system_error>

namespace pulse {
namespace detail {

// Same bit values as the public pulse::IoEvents.
enum PollFlags : unsigned {
    kPollReadable = 1u << 0,
    kPollWritable = 1u << 1,
    kPollError = 1u << 2,
    kPollHangup = 1u << 3,
    // Interest-only flag: request edge-triggered notification (PF-02).
    kPollEdgeTriggered = 1u << 16,
};

struct PollEvent {
    void* context;   // the pointer passed to add(); may be cleared by the loop
    unsigned events; // PollFlags that fired
};

class Poller {
public:
    virtual ~Poller() {}

    // Start watching `handle` for `interest` (PollFlags). `context` is returned
    // in every PollEvent for this handle and must not be null.
    virtual std::error_code add(NativeHandle handle, unsigned interest, void* context) = 0;
    virtual std::error_code modify(NativeHandle handle, unsigned interest, void* context) = 0;
    // Stop watching. Removing a handle that was already closed is not an error.
    virtual std::error_code remove(NativeHandle handle) = 0;

    // Edge-triggered handles: the caller tried to read (kPollReadable) or
    // write (kPollWritable) and stopped before the next event can be relied
    // on: the call would block, or returned less than asked. Backends with
    // true edge notification (epoll, kqueue) ignore it; the AFD backend
    // re-arms that direction, which it suspends after each report so a
    // writable socket does not wake the loop forever.
    virtual void rearm(NativeHandle handle, unsigned directions) {
        (void)handle;
        (void)directions;
    }

    // Wait until `deadline` (steady-clock nanoseconds; kNoDeadline = forever;
    // a deadline already passed = poll) and fill at most maxEvents entries
    // of `out`. Returns the number filled; 0 on timeout, wake-up or EINTR.
    // Wake-up and timer events are consumed internally and never returned.
    virtual int wait(PollEvent* out, int maxEvents, Nanos deadline, std::error_code& ec) = 0;

    // Interrupt a wait() in progress, or make the next one return at once.
    // Callable from any thread (EM-04).
    virtual void wakeup() noexcept = 0;

    // Backend name for diagnostics: "epoll", "kqueue", "afd" or "poll".
    virtual const char* name() const noexcept = 0;
};

// Defined by the backend compiled for this platform.
std::unique_ptr<Poller> createPoller(std::error_code& ec);

} // namespace detail
} // namespace pulse
