// Test seam for TcpServer. Not installed; used by tests/test_tcp_limits.cpp.
#pragma once

namespace pulse {
class TcpServer;
namespace detail {

struct TcpServerAccess {
    // The next `count` accept() calls on `server` fail with the system error
    // `error`, leaving the pending connection in the backlog.
    static void failAccepts(TcpServer& server, int count, int error);
};

} // namespace detail
} // namespace pulse
