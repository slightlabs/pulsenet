// pulse::TcpConnection: one established (or establishing) TCP stream
// (TC-01..TC-10).
//
// Connections are created by TcpServer and TcpClient and held through
// TcpConnectionPtr (std::shared_ptr). Every callback receives the pointer,
// so a connection stays alive for the length of the callback even if its
// owner lets go of it (CC-10). All methods must be called on the loop
// thread, except sendFromAnyThread() (CC-01, CC-02).
//
// States: Connecting -> Connected -> Disconnecting -> Disconnected. send()
// outside Connected returns pulse::error::not_connected and queues nothing.
//
// A connection lives on one EventManager at a time; moveTo() hands it to
// another (TC-11).
#pragma once

#include "pulsenet/buffer.h"
#include "pulsenet/byte_view.h"
#include "pulsenet/config.h"
#include "pulsenet/endpoint.h"
#include "pulsenet/function.h"
#include "pulsenet/native_handle.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <system_error>

namespace pulse {

class EventManager;
class TcpConnection;
typedef std::shared_ptr<TcpConnection> TcpConnectionPtr;

enum class TcpState { Connecting, Connected, Disconnecting, Disconnected };

// TCP keep-alive (TC-06). Zero leaves a setting at the OS default. Tuning
// a platform cannot do returns pulse::errc::not_supported (PL-04).
struct TcpKeepAlive {
    TcpKeepAlive() : enabled(false), idle(0), interval(0), count(0) {}
    bool enabled;
    std::chrono::seconds idle;     // idle time before the first probe
    std::chrono::seconds interval; // between probes
    int count;                     // unanswered probes before the connection drops
};

// Per-connection settings, used by TcpServer and TcpClient.
struct TcpConnectionOptions {
    TcpConnectionOptions()
        : noDelay(true), highWatermark(64u * 1024 * 1024), sendQueueLimit(256u * 1024 * 1024),
          maxReadPerEvent(256u * 1024), idleTimeout(0), sendBufferSize(0), receiveBufferSize(0) {}

    bool noDelay;                          // TCP_NODELAY, on by default (TC-06)
    std::size_t highWatermark;             // onHighWatermark threshold for queued bytes (TC-01)
    std::size_t sendQueueLimit;            // most bytes queued before the connection is closed; 0 = no limit (TC-12)
    std::size_t maxReadPerEvent;           // bytes read per readiness event before yielding (EM-11)
    std::chrono::milliseconds idleTimeout; // close after this long without traffic; 0 = never (TC-08)
    int sendBufferSize;                    // SO_SNDBUF, set before the handshake; 0 = OS default
    int receiveBufferSize;                 // SO_RCVBUF, set before the handshake; 0 = OS default
    TcpKeepAlive keepAlive;
};

typedef Function<void(const TcpConnectionPtr&)> TcpConnectionCallback;
typedef Function<void(const TcpConnectionPtr&, Buffer&)> TcpDataCallback;
typedef Function<void(const TcpConnectionPtr&, std::error_code)> TcpCloseCallback;
typedef Function<void(const TcpConnectionPtr&, std::size_t)> TcpHighWatermarkCallback;

class TcpConnection : public std::enable_shared_from_this<TcpConnection> {
public:
    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;

    // --- identity (TC-10) ------------------------------------------------------
    PULSE_API std::uint64_t id() const noexcept; // unique in the process
    PULSE_API TcpState state() const noexcept;
    PULSE_API bool connected() const noexcept;
    PULSE_API const Endpoint& localEndpoint() const noexcept;
    PULSE_API const Endpoint& peerEndpoint() const noexcept;
    PULSE_API NativeHandle nativeHandle() const noexcept;
    // Null once the EventManager has been destroyed.
    PULSE_API EventManager* loop() const noexcept;

    // --- sending (TC-02, TC-03) -----------------------------------------------------
    // Never blocks: writes what the socket takes now and queues the rest,
    // which is flushed as the socket becomes writable.
    //
    // If the peer reads too slowly and a send would take the queue over
    // TcpConnectionOptions::sendQueueLimit, the connection closes with
    // pulse::error::send_queue_full (TC-12): a stream cannot lose bytes and
    // go on. Use onHighWatermark to act earlier. A send that finds the queue
    // empty is always accepted, whatever its size.
    PULSE_API std::error_code send(ByteView data);
    // Takes ownership of the bytes: queued without a copy.
    PULSE_API std::error_code send(std::string&& data);
    // Gather send of several pieces in one system call.
    PULSE_API std::error_code send(const ByteView* parts, std::size_t count);
    // Sends everything readable in `data` and consumes it.
    PULSE_API std::error_code send(Buffer& data);
    // Any thread: copies `data` and sends it on the loop thread (CC-02).
    PULSE_API void sendFromAnyThread(std::string data);

    // Between cork() and uncork(), small sends are collected and written
    // together, with one system call (PF-14). Use it around several sends
    // in a row; framed() does so by itself while it delivers several frames
    // at once. Calls nest. Data over 64 KiB is written without waiting.
    PULSE_API void cork();
    PULSE_API void uncork();

    // Bytes queued and not yet accepted by the socket.
    PULSE_API std::size_t bytesQueued() const noexcept;

    // --- closing (TC-04, TC-05) ------------------------------------------------------
    // Half-close after the queue is flushed; onClose fires once the peer
    // closes its side too.
    PULSE_API void shutdown();
    // Close now. Queued data is discarded; onClose fires with no error.
    PULSE_API void close();
    // Close now with a reset (SO_LINGER 0): the peer sees ECONNRESET.
    PULSE_API void abort();

    // --- flow control (TC-07) -----------------------------------------------------
    PULSE_API void pauseRead();
    // Bytes left unconsumed in the input Buffer are offered to onData again
    // (from the loop, not from inside resumeRead()), then reading continues.
    PULSE_API void resumeRead();
    PULSE_API bool readPaused() const noexcept;

    // --- options (TC-06, TC-08) -------------------------------------------------------
    PULSE_API std::error_code setNoDelay(bool on);
    PULSE_API std::error_code setKeepAlive(const TcpKeepAlive& keepAlive);
    // Prefer TcpConnectionOptions: shrinking the receive buffer after the
    // handshake can stall the peer on TCP's zero-window probe timer.
    PULSE_API std::error_code setSendBufferSize(int bytes);
    PULSE_API std::error_code setReceiveBufferSize(int bytes);
    PULSE_API void setHighWatermark(std::size_t bytes);
    PULSE_API void setSendQueueLimit(std::size_t bytes); // 0 = no limit
    // Close with pulse::error::idle_timeout after `timeout` without traffic
    // in either direction; zero turns it off.
    PULSE_API void setIdleTimeout(std::chrono::milliseconds timeout);

    // --- per-connection callbacks -------------------------------------------------
    // Each replaces, for this connection only, the callback set on its
    // TcpServer or TcpClient.
    PULSE_API void onData(TcpDataCallback cb);
    // The send queue is empty again. Never called from inside send(): when
    // send() writes everything at once, it fires later from the loop.
    PULSE_API void onWriteComplete(TcpConnectionCallback cb);
    PULSE_API void onHighWatermark(TcpHighWatermarkCallback cb);
    // The peer half-closed. Without this callback the connection closes
    // as soon as its queue is flushed (TC-05).
    PULSE_API void onPeerShutdown(TcpConnectionCallback cb);
    PULSE_API void onClose(TcpCloseCallback cb);

    // --- user context (TC-09) ---------------------------------------------------------
    PULSE_API void setContext(std::shared_ptr<void> context);
    PULSE_API const std::shared_ptr<void>& context() const noexcept;
    template <class T> std::shared_ptr<T> contextAs() const { return std::static_pointer_cast<T>(context()); }

    // --- moving to another loop (TC-11) ---------------------------------------------
    // Move this connection to `target`: from then on its I/O, timers and
    // callbacks run on target's thread. Call on the connection's current loop
    // thread, typically from one of its callbacks.
    //
    // The move takes effect after the current callback returns. Reading stops
    // at once: framed() stops between frames, and bytes left in the input
    // Buffer are offered to onData again on the new loop. The socket stays
    // open throughout, and data arriving meanwhile waits in the kernel.
    // `onMoved` runs on target's thread when the connection is registered
    // there, before any further callback. Until then, reach the connection
    // only through sendFromAnyThread(): it, and all other queued work for the
    // connection, follows it to the new loop.
    //
    // Errors: not_connected (not Connected or Disconnecting), move_in_progress,
    // not_supported (connections of a TcpClient stay on the client's loop).
    // If the connection closes before the move happens, onClose runs and
    // onMoved does not. `target` must be running and outlive the connection,
    // like a pool loop.
    PULSE_API std::error_code moveTo(EventManager& target, TcpConnectionCallback onMoved = TcpConnectionCallback());
    // True from moveTo() until the connection is registered on its new loop.
    PULSE_API bool moving() const noexcept;

    // --- counters (CC-14) -------------------------------------------------------------
    PULSE_API std::uint64_t bytesReceived() const noexcept;
    PULSE_API std::uint64_t bytesSent() const noexcept;

protected:
    // Created only by the library (as its implementation class).
    TcpConnection() {}
    ~TcpConnection() {}
};

} // namespace pulse
