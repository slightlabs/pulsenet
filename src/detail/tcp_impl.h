// TcpConnection internals shared by tcp_connection.cpp, tcp_server.cpp and
// tcp_client.cpp. Not installed.
#pragma once

#include "pulsenet/io_watcher.h"
#include "pulsenet/tcp_connection.h"
#include "pulsenet/timer.h"

#include "detail/clock.h"
#include "detail/loop_impl.h"

#include <atomic>
#include <deque>
#include <memory>
#include <string>

namespace pulse {
namespace detail {

// Callbacks set on a TcpServer or TcpClient, shared with its connections so
// they outlive the owner if the user keeps a connection.
struct TcpHandlers {
    TcpDataCallback onData;
    TcpConnectionCallback onWriteComplete;
    TcpHighWatermarkCallback onHighWatermark;
    TcpConnectionCallback onPeerShutdown;
    TcpCloseCallback onClose;
};

class TcpConnectionImpl;

// Implemented by TcpServer and TcpClient to follow their connections.
class TcpOwner {
public:
    // Whether connections may move to another loop (TC-11). A TcpClient
    // keeps its connection on its own loop, where its reconnect logic runs.
    virtual bool canMove() const { return true; }
    // On the connection's current loop, just before it leaves for `target`:
    // the owner updates its registry, and may replace conn->owner_.
    virtual void connectionMoving(const std::shared_ptr<TcpConnectionImpl>& conn, EventManager& target) {
        (void)conn;
        (void)target;
    }
    // Connecting -> Connected (client side only).
    virtual void connectionEstablished(const TcpConnectionPtr& conn) = 0;
    // A connect attempt failed; no onClose is fired for it.
    virtual void connectFailed(const TcpConnectionPtr& conn, std::error_code ec) = 0;
    // An established connection closed, after its onClose callback ran.
    virtual void connectionClosed(const TcpConnectionPtr& conn, std::error_code ec) = 0;

protected:
    virtual ~TcpOwner() {}
};

class TcpConnectionImpl : public TcpConnection, public LoopResource {
public:
    TcpConnectionImpl(EventManager& loop, NativeHandle fd, TcpState initial, const TcpConnectionOptions& options,
                      std::shared_ptr<TcpHandlers> handlers, TcpOwner* owner);
    ~TcpConnectionImpl() override;

    // Register with the loop and apply socket options. For an accepted
    // socket the connection is Connected; for an outgoing one, Connecting
    // until the socket reports writable.
    std::error_code start();
    // Fail a Connecting connection (connect timeout).
    void failConnect(std::error_code ec);
    // Close without any callback: used by owners being destroyed.
    void closeSilently();
    void detachOwner() noexcept { owner_ = nullptr; }

    void onLoopDestroyed() override;

    // The loop the connection lives on. Written only by that loop's thread
    // (and once by the loop it moves to), read from any thread to route
    // posted work (TC-11).
    EventManager* home() const noexcept { return loop_.load(std::memory_order_acquire); }
    // Run `task` on the connection's loop, following it if it moves: a task
    // that reaches a loop the connection has left is passed on. Any thread.
    void post(Task task);
    // The same for a member function or a send, without the extra allocation.
    void postCall(void (TcpConnectionImpl::*method)());
    void postSend(std::string data);

    // --- moving to another loop (TC-11) ---
    std::error_code moveTo(EventManager& target, TcpConnectionCallback onMoved);
    void finishMoveOut();                      // on the old loop, after the callback that asked for the move
    void adopt(TcpConnectionCallback onMoved); // on the new loop

    // --- state (accessed by the public TcpConnection methods) ---
    std::atomic<EventManager*> loop_;
    EventManager* linkedTo_; // the loop whose resource list holds this connection, if any
    std::uint64_t id_;
    TcpState state_;
    NativeHandle fd_;
    std::unique_ptr<IoWatcher> watcher_; // bound to loop_; replaced when the connection moves
    Endpoint local_;
    Endpoint peer_;
    TcpConnectionOptions options_;

    Buffer input_;                   // without storage while idle: see borrowInput()
    std::deque<std::string> output_; // queued bytes; the front chunk starts at frontOffset_
    std::size_t frontOffset_;
    std::size_t queued_;
    unsigned corks_;  // cork() calls not undone yet
    bool corkedOnly_; // everything queued was sent while corked: the socket has not been tried

    std::shared_ptr<TcpHandlers> shared_;
    TcpHandlers own_; // per-connection overrides
    TcpOwner* owner_;
    std::shared_ptr<void> ownerKeepAlive_; // keeps owner_ valid across threads (TS-07 hand-off)

    bool readPaused_;
    bool readScheduled_;
    bool peerShutdown_;         // the peer half-closed (read returned 0)
    bool shutdownRequested_;    // half-close once the queue is flushed
    bool writeShutdown_;        // our side is half-closed
    bool writeCompletePending_; // a deferred onWriteComplete is posted
    bool redeliver_;            // resumeRead() with bytes left in input_
    bool moving_;               // moveTo() was called; the move has not finished
    EventManager* moveTarget_;
    TcpConnectionCallback moveDone_;

    std::unique_ptr<Timer> idleTimer_;
    Nanos lastActivity_;

    std::shared_ptr<void> context_;
    std::uint64_t bytesReceived_;
    std::uint64_t bytesSent_;

    // --- behaviour ---
    void handleEvents(unsigned events);
    void handleConnectResult(unsigned events);
    void handleRead(bool untilBlocked);
    void readSocket(const TcpConnectionPtr& guard, bool untilBlocked);
    void borrowInput();
    void settleInput();
    void handleWrite();
    void scheduleRead();
    void runScheduledRead();
    void scheduleWriteComplete();
    void runWriteComplete();
    void redeliverBuffered();
    std::error_code sendParts(const ByteView* parts, std::size_t count, std::string* owned);
    void enqueue(const unsigned char* data, std::size_t size);
    // Write queued data until the socket would block; false if the connection closed.
    bool flush(std::error_code* error = nullptr);
    void uncork();
    void flushCorked();
    void writeCorkedBeforeClose();
    void handlePeerShutdown();
    void shutdownWrite();
    void closeWithError(std::error_code ec);
    void releaseSocket();
    void touch();
    void armIdleTimer(Nanos delay);
    std::error_code applyOptions();
    void linkTo(EventManager& target);
    void unlink();

    TcpDataCallback& dataCallback() { return own_.onData ? own_.onData : shared_->onData; }
    TcpConnectionCallback& writeCompleteCallback() {
        return own_.onWriteComplete ? own_.onWriteComplete : shared_->onWriteComplete;
    }
    TcpHighWatermarkCallback& highWatermarkCallback() {
        return own_.onHighWatermark ? own_.onHighWatermark : shared_->onHighWatermark;
    }
    TcpConnectionCallback& peerShutdownCallback() {
        return own_.onPeerShutdown ? own_.onPeerShutdown : shared_->onPeerShutdown;
    }
    TcpCloseCallback& closeCallback() { return own_.onClose ? own_.onClose : shared_->onClose; }

    TcpConnectionPtr self() { return shared_from_this(); }
};

inline TcpConnectionImpl& impl(TcpConnection& c) { return static_cast<TcpConnectionImpl&>(c); }
// TcpConnectionImpl::post() for a public pointer.
inline void postToConnection(const TcpConnectionPtr& conn, Task task) {
    static_cast<TcpConnectionImpl&>(*conn).post(std::move(task));
}
inline const TcpConnectionImpl& impl(const TcpConnection& c) { return static_cast<const TcpConnectionImpl&>(c); }

std::error_code applyKeepAlive(NativeHandle fd, const TcpKeepAlive& keepAlive);

// Set by an object's destructor so a method that invoked a user callback can
// tell whether the object still exists afterwards.
struct AliveFlag {
    AliveFlag() : flag_(nullptr) {}
    ~AliveFlag() {
        if (flag_) *flag_ = false;
    }
    bool* flag_;
};
struct AliveGuard {
// The flag points at this guard only while the guard exists: the destructor
// restores the previous pointer, so GCC's dangling-pointer warning is a
// false positive here.
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 12
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdangling-pointer"
#endif
    explicit AliveGuard(AliveFlag& f) : owner(f), previous(f.flag_), alive(true) { f.flag_ = &alive; }
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 12
#  pragma GCC diagnostic pop
#endif
    ~AliveGuard() {
        if (alive) owner.flag_ = previous;
        else if (previous) *previous = false;
    }
    AliveFlag& owner;
    bool* previous;
    bool alive;
};

} // namespace detail
} // namespace pulse
