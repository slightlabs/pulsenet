// Internal backend interface (EM-12). Not installed; not part of the public API.
//
// One implementation per platform, selected at build time by the Makefile:
//   src/backend/epoll/   Linux
//   src/backend/kqueue/  macOS, FreeBSD
//   src/backend/afd/     Windows: AFD polling via an I/O completion port (PL-07..09)
//
// The interface is readiness-based on every platform, so connection code
// above it is shared. A Poller is owned by one EventManager and used only on
// that loop's thread, except wakeup(), which any thread may call.
#ifndef PULSE_DETAIL_POLLER_H
#define PULSE_DETAIL_POLLER_H

#include "pulsenet/config.h"
#include "pulsenet/native_handle.h"

#include <memory>
#include <system_error>

namespace pulse {
namespace detail {

enum PollFlags : unsigned {
    kPollReadable = 1u << 0,
    kPollWritable = 1u << 1,
    kPollError = 1u << 2,
    kPollHangup = 1u << 3,
};

struct PollEvent {
    void* context;   // the pointer passed to add()
    unsigned events; // PollFlags that fired
};

class Poller {
public:
    virtual ~Poller() {}

    // Start watching `handle` for `interest` (PollFlags). `context` is returned
    // in every PollEvent for this handle.
    virtual std::error_code add(NativeHandle handle, unsigned interest, void* context) = 0;
    virtual std::error_code modify(NativeHandle handle, unsigned interest, void* context) = 0;
    virtual std::error_code remove(NativeHandle handle) = 0;

    // Wait up to timeoutMs (-1 = forever, 0 = poll) and fill at most maxEvents
    // entries of `out`. Returns the number filled; 0 on timeout or wake-up.
    virtual int wait(PollEvent* out, int maxEvents, int timeoutMs, std::error_code& ec) = 0;

    // Interrupt a wait() in progress. Callable from any thread (EM-04).
    virtual void wakeup() noexcept = 0;

    // Backend name for diagnostics: "epoll", "kqueue" or "afd".
    virtual const char* name() const noexcept = 0;
};

// Defined by the backend compiled for this platform.
std::unique_ptr<Poller> createPoller(std::error_code& ec);

} // namespace detail
} // namespace pulse

#endif // PULSE_DETAIL_POLLER_H
