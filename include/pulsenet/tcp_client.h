// pulse::TcpClient: an outgoing TCP connection with optional
// auto-reconnect and fail-over (TL-01..TL-06).
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/endpoint.h"
#include "pulsenet/function.h"
#include "pulsenet/tcp_connection.h"

#include <chrono>
#include <system_error>
#include <vector>

namespace pulse {

class EventManager;

// Exponential back-off between attempts (TL-04).
struct TcpReconnect {
    TcpReconnect()
        : enabled(false), initialDelay(100), maxDelay(30000), multiplier(2.0), jitter(0.2) {}
    bool enabled;
    std::chrono::milliseconds initialDelay;
    std::chrono::milliseconds maxDelay;
    double multiplier;
    double jitter; // 0.2 = each delay varies randomly by up to +/-20%
};

struct TcpClientOptions {
    TcpClientOptions() : connectTimeout(10000), bindLocal(false) {}
    std::chrono::milliseconds connectTimeout; // 0 = no timeout (TL-02)
    bool bindLocal;                           // bind to localEndpoint first (TL-03)
    Endpoint localEndpoint;
    TcpReconnect reconnect;
    TcpConnectionOptions connection;
};

class TcpClient {
public:
    typedef Function<void(std::error_code)> ErrorCallback;

    PULSE_API TcpClient(EventManager& loop, const Endpoint& remote,
                        const TcpClientOptions& options = TcpClientOptions());
    // Endpoints are tried in order, wrapping around (TL-05).
    PULSE_API TcpClient(EventManager& loop, const std::vector<Endpoint>& remotes,
                        const TcpClientOptions& options = TcpClientOptions());
    // Disconnects without calling onClose.
    PULSE_API ~TcpClient();

    TcpClient(const TcpClient&) = delete;
    TcpClient& operator=(const TcpClient&) = delete;

    PULSE_API void onConnect(TcpConnectionCallback cb);
    // One failed attempt: refused, timed out (pulse::error::connect_timeout) ...
    PULSE_API void onConnectError(ErrorCallback cb);
    PULSE_API void onData(TcpDataCallback cb);
    PULSE_API void onWriteComplete(TcpConnectionCallback cb);
    PULSE_API void onHighWatermark(TcpHighWatermarkCallback cb);
    PULSE_API void onPeerShutdown(TcpConnectionCallback cb);
    // An established connection closed. With reconnect enabled, the next
    // attempt is scheduled after this returns, unless disconnect() was called.
    PULSE_API void onClose(TcpCloseCallback cb);

    // Start connecting (TL-01). Results arrive through the callbacks, never
    // inside this call. No effect while connecting or connected.
    PULSE_API void connect();
    // Stop reconnecting and close the connection; onClose fires if one
    // was established (TL-06).
    PULSE_API void disconnect();

    // The established connection, or null.
    PULSE_API TcpConnectionPtr connection() const;
    PULSE_API bool connected() const noexcept;
    // The endpoint of the current or most recent attempt.
    PULSE_API Endpoint remoteEndpoint() const;

    struct Impl;

private:
    Impl* impl_;
};

} // namespace pulse
