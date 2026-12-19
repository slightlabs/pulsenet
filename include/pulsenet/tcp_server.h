// pulse::TcpServer: listen and accept TCP connections (TS-01..TS-06, TS-08).
//
// Accepted connections live on the server's EventManager, or, with
// setLoopPool(), on the pool's loops in turn (TS-07), or on the loop a
// setLoopSelector() callback picks (TS-09). A connection can later move to
// another loop with TcpConnection::moveTo() (TC-11). The server keeps a
// reference to each one until it closes; callbacks set here apply to every
// connection unless the connection replaces them.
//
// With a loop pool, a connection's callbacks (onAccept included) run on its
// own loop's thread, so they may run on several threads at once. Set every
// callback before start(), and keep the pool running until the server is
// destroyed.
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/endpoint.h"
#include "pulsenet/function.h"
#include "pulsenet/tcp_connection.h"

#include <cstddef>
#include <system_error>

namespace pulse {

class EventManager;
class EventLoopThreadPool;

namespace detail {
struct TcpServerAccess; // library-internal test seam
}

struct TcpServerOptions {
    TcpServerOptions()
        : reuseAddress(true), reusePort(false), backlog(1024), v6Only(-1), maxConnections(0), maxAcceptsPerEvent(64) {}

    bool reuseAddress;              // SO_REUSEADDR (TS-02)
    bool reusePort;                 // SO_REUSEPORT; not_supported where missing
    int backlog;                    // listen() backlog
    int v6Only;                     // IPV6_V6ONLY: 1, 0, or -1 for the OS default
    std::size_t maxConnections;     // 0 = unlimited; extra connections close at once (TS-06)
    std::size_t maxAcceptsPerEvent; // accepts per readiness event before yielding (TS-04, EM-11)
    TcpConnectionOptions connection;
};

class TcpServer {
public:
    // Return false to reject the connection (TS-03).
    typedef Function<bool(const TcpConnectionPtr&)> AcceptCallback;
    typedef Function<void(std::error_code)> ErrorCallback;
    // Picks the loop for a new connection from the peer's address; null
    // means the default (the pool's next loop, or the server's own).
    typedef Function<EventManager*(const Endpoint& peer)> LoopSelector;

    PULSE_API TcpServer(EventManager& loop, const Endpoint& listenOn,
                        const TcpServerOptions& options = TcpServerOptions());
    // Stops listening and closes every connection without calling onClose.
    PULSE_API ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    PULSE_API void onAccept(AcceptCallback cb);
    PULSE_API void onData(TcpDataCallback cb);
    PULSE_API void onWriteComplete(TcpConnectionCallback cb);
    PULSE_API void onHighWatermark(TcpHighWatermarkCallback cb);
    PULSE_API void onPeerShutdown(TcpConnectionCallback cb);
    PULSE_API void onClose(TcpCloseCallback cb);
    // accept() failures. Accepting resumes by itself (TS-10). Running out of
    // descriptors (TS-05) is reported at most once a second.
    PULSE_API void onAcceptError(ErrorCallback cb);

    // Hand accepted connections to `pool`'s loops, round robin (TS-07).
    // Call before start(). A pool of 0 threads keeps them on this loop.
    PULSE_API void setLoopPool(EventLoopThreadPool& pool);
    // Choose each accepted connection's loop yourself (TS-09). Runs on the
    // server's loop before the connection is set up, so keep it quick. The
    // loop it returns must be running and outlive its connections: the
    // server's own loop, a pool's loop (pool.at(i)) or one of your own.
    // Call before start().
    PULSE_API void setLoopSelector(LoopSelector selector);

    // Bind and listen. Port 0 picks a free port: see localEndpoint() (TS-01).
    PULSE_API std::error_code start();
    // Stop accepting; open connections are unaffected (TS-08).
    PULSE_API void stop();
    // Close every open connection (onClose fires for each).
    PULSE_API void closeAll();

    PULSE_API bool listening() const noexcept;
    PULSE_API Endpoint localEndpoint() const;
    PULSE_API std::size_t connectionCount() const noexcept;

    struct Impl;

private:
    friend struct detail::TcpServerAccess;
    Impl* impl_;
};

} // namespace pulse
