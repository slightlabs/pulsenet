#include "pulsenet/error.h"

#include <cerrno>
#include <string>

namespace pulse {
namespace {

// errno values, as used by POSIX system_category and by generic_category on
// every platform.
bool matchErrno(int value, errc cond) noexcept {
    switch (cond) {
    case errc::connection_reset: return value == ECONNRESET;
    case errc::connection_refused: return value == ECONNREFUSED;
    case errc::connection_aborted: return value == ECONNABORTED;
    case errc::timed_out: return value == ETIMEDOUT;
    case errc::address_in_use: return value == EADDRINUSE;
    case errc::not_supported:
#if defined(ENOTSUP) && defined(EOPNOTSUPP) && ENOTSUP != EOPNOTSUPP
        return value == EOPNOTSUPP || value == ENOTSUP;
#else
        return value == EOPNOTSUPP;
#endif
    }
    return false;
}

#if defined(PULSE_PLATFORM_WINDOWS)
// Winsock codes, spelled as numbers so this file needs no <winsock2.h>.
bool matchWinsock(int value, errc cond) noexcept {
    switch (cond) {
    case errc::connection_reset: return value == 10054;   // WSAECONNRESET
    case errc::connection_refused: return value == 10061; // WSAECONNREFUSED
    case errc::connection_aborted: return value == 10053; // WSAECONNABORTED
    case errc::timed_out: return value == 10060;          // WSAETIMEDOUT
    case errc::address_in_use: return value == 10048;     // WSAEADDRINUSE
    case errc::not_supported: return value == 10045;      // WSAEOPNOTSUPP
    }
    return false;
}
#endif

class ErrorCategory : public std::error_category {
public:
    ErrorCategory() {} // const objects need a user-provided constructor (Clang 3.4)
    const char* name() const noexcept override { return "pulsenet"; }

    std::string message(int value) const override {
        switch (static_cast<error>(value)) {
        case error::not_supported: return "operation not supported on this platform";
        case error::loop_already_exists: return "an EventManager already exists on this thread";
        case error::not_connected: return "connection is not in the Connected state";
        case error::message_truncated: return "datagram truncated";
        case error::connect_timeout: return "connect timed out";
        case error::send_queue_full: return "send queue full";
        case error::no_event_manager: return "the EventManager has been destroyed";
        case error::already_started: return "already started";
        case error::loop_destroyed: return "the EventManager was destroyed";
        case error::idle_timeout: return "idle timeout";
        case error::invalid_address: return "invalid address";
        case error::interface_not_found: return "network interface not found";
        case error::not_open: return "socket not open";
        case error::too_many_connections: return "too many connections";
        case error::frame_too_large: return "frame too large";
        case error::invalid_frame: return "invalid frame";
        case error::move_in_progress: return "the connection is already moving to another EventManager";
        }
        return "unknown pulse error";
    }
};

class ErrcCategory : public std::error_category {
public:
    ErrcCategory() {}
    const char* name() const noexcept override { return "pulsenet.errc"; }

    std::string message(int value) const override {
        switch (static_cast<errc>(value)) {
        case errc::connection_reset: return "connection reset by peer";
        case errc::connection_refused: return "connection refused";
        case errc::connection_aborted: return "connection aborted";
        case errc::timed_out: return "timed out";
        case errc::address_in_use: return "address in use";
        case errc::not_supported: return "not supported";
        }
        return "unknown pulse condition";
    }

    bool equivalent(const std::error_code& code, int condition) const noexcept override {
        const errc cond = static_cast<errc>(condition);
        const std::error_category& cat = code.category();

        if (cat == errorCategory()) {
            switch (static_cast<error>(code.value())) {
            case error::not_supported: return cond == errc::not_supported;
            case error::connect_timeout:
            case error::idle_timeout: return cond == errc::timed_out;
            default: return false;
            }
        }
        if (cat == std::generic_category()) return matchErrno(code.value(), cond);
        if (cat == std::system_category()) {
#if defined(PULSE_PLATFORM_WINDOWS)
            return matchWinsock(code.value(), cond);
#else
            return matchErrno(code.value(), cond);
#endif
        }
        return false;
    }
};

} // namespace

const std::error_category& errorCategory() noexcept {
    static const ErrorCategory instance;
    return instance;
}

const std::error_category& errcCategory() noexcept {
    static const ErrcCategory instance;
    return instance;
}

} // namespace pulse
