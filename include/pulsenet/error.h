// Error handling (CC-07, PL-03).
//
// Two enums, following the std::errc / std::error_code split:
//
//   pulse::error  error *codes* Pulse itself produces, in pulse::errorCategory().
//                 OS failures keep their native code (errno, WSA) in
//                 std::system_category().
//
//   pulse::errc   portable error *conditions*. Compare any error_code against
//                 them to test for a failure the same way on every platform:
//
//                   if (ec == pulse::errc::connection_reset) { ... }
//
//                 This matches ECONNRESET on POSIX and WSAECONNRESET on
//                 Windows without relying on the standard library's mapping.
#pragma once

#include "pulsenet/config.h"

#include <system_error>

namespace pulse {

enum class error {
    // 0 is reserved for "no error".
    not_supported = 1,    // option or feature missing on this platform (PL-04)
    loop_already_exists,  // a second EventManager on one thread (EM-01)
    not_connected,        // send() outside the Connected state
    message_truncated,    // datagram larger than the receive buffer (UD-06)
    connect_timeout,      // TcpClient connect timeout expired (TL-02)
    send_queue_full,      // send queue limit reached (UD-03, TC-12)
    no_event_manager,     // the handle's EventManager has been destroyed
    already_started,      // start() on a handle that is already active
    loop_destroyed,       // closed because its EventManager was destroyed (CC-11)
    idle_timeout,         // TcpConnection idle timeout expired (TC-08)
    invalid_address,      // text is not a numeric IPv4/IPv6 address or endpoint
    interface_not_found,  // no network interface matches (MC-03)
    not_open,             // the socket has not been opened (bound or connected) yet
    too_many_connections, // TcpServer connection limit reached (TS-06)
    frame_too_large,      // a frame is over the codec's maxFrameSize (CC-05)
    invalid_frame,        // malformed frame, or a payload the codec cannot frame (CC-05)
    move_in_progress,     // TcpConnection::moveTo() while a move is still pending (TC-11)
};

enum class errc {
    // 0 is reserved for "no error".
    connection_reset = 1,
    connection_refused,
    connection_aborted,
    timed_out,
    address_in_use,
    not_supported,
};

PULSE_API const std::error_category& errorCategory() noexcept;
PULSE_API const std::error_category& errcCategory() noexcept;

inline std::error_code make_error_code(error e) noexcept {
    return std::error_code(static_cast<int>(e), errorCategory());
}

inline std::error_condition make_error_condition(errc e) noexcept {
    return std::error_condition(static_cast<int>(e), errcCategory());
}

} // namespace pulse

namespace std {
template <> struct is_error_code_enum<pulse::error> : true_type {};
template <> struct is_error_condition_enum<pulse::errc> : true_type {};
} // namespace std
