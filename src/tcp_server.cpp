#include "pulsenet/tcp_server.h"
#include "pulsenet/error.h"
#include "pulsenet/event_loop_thread.h"

#include "detail/sys.h"
#include "detail/thread_check.h"
#include "detail/log.h"
#include "detail/tcp_impl.h"
#include "detail/tcp_testing.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(PULSE_PLATFORM_POSIX)
#  include <cerrno>
#  include <fcntl.h>
#endif

namespace pulse {

using detail::TcpConnectionImpl;

namespace {

// State shared between the server (on its loop) and connections handed off
// to pool loops (TS-07). Handed-off connections keep it alive, so it may
// outlive the server.
struct HandOff : detail::TcpOwner {
    struct Entry {
        TcpConnectionPtr conn; // on any loop: reach it with detail::postToConnection()
    };

    HandOff() : count(0), detached(false), server(nullptr), base(nullptr) {}

    std::mutex mutex;
    std::unordered_map<std::uint64_t, Entry> connections; // guarded by mutex
    std::atomic<std::size_t> count;                       // handed off and not closed yet, in flight included
    bool detached;                                        // guarded by mutex: the server or its loop is gone
    TcpServer::AcceptCallback acceptCb;                   // set before start(); read on every loop
    void* server;                                         // the TcpServer::Impl; touched only on the server's loop
    EventManager* base;                                   // the server's loop

    void connectionEstablished(const TcpConnectionPtr&) override {}
    void connectFailed(const TcpConnectionPtr&, std::error_code) override {}
    // On the connection's loop.
    void connectionClosed(const TcpConnectionPtr& conn, std::error_code) override { forget(conn->id()); }
    // Entries do not record a loop, so a move needs no change here.

    void forget(std::uint64_t id) {
        TcpConnectionPtr last; // released outside the lock
        std::lock_guard<std::mutex> lock(mutex);
        std::unordered_map<std::uint64_t, Entry>::iterator it = connections.find(id);
        if (it == connections.end()) return;
        last = std::move(it->second.conn);
        connections.erase(it);
        count.fetch_sub(1, std::memory_order_relaxed);
    }
};

const int kFirstRetryMs = 10; // after a failed accept() (TS-10)
const int kMaxRetryMs = 1000;
const detail::Nanos kExhaustedReportInterval = 1000000000; // one report a second while out of descriptors

// An accepted descriptor on its way to another loop: closed if the task
// never runs (its loop was destroyed first).
struct PendingSocket {
    PendingSocket(NativeHandle f, std::shared_ptr<HandOff> h) : fd(f), handOff(std::move(h)) {}
    ~PendingSocket() {
        if (fd != kInvalidHandle) {
            detail::closeSocket(fd);
            handOff->count.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    NativeHandle release() {
        NativeHandle f = fd;
        fd = kInvalidHandle;
        return f;
    }
    NativeHandle fd;
    std::shared_ptr<HandOff> handOff;
};

} // namespace

struct TcpServer::Impl : detail::TcpOwner, detail::LoopResource {
    Impl(EventManager& eventManager, const Endpoint& listenOn, const TcpServerOptions& serverOptions)
        : loop(&eventManager), endpoint(listenOn), options(serverOptions),
          handlers(std::make_shared<detail::TcpHandlers>()), listenFd(kInvalidHandle), watcher(eventManager),
          acceptLater(eventManager), retryDelayMs(kFirstRetryMs), lastExhaustedReport(0), failAccepts(0),
          failAcceptError(0), reserveFd(-1), pool(nullptr), handOff(std::make_shared<HandOff>()) {
        handOff->server = this;
        handOff->base = &eventManager;
        detail::LoopAccess::impl(eventManager).linkResource(this);
    }

    ~Impl() override {
        stopListening();
        detachConnections();
        detachHandOff(true);
        if (loop) detail::LoopAccess::impl(*loop).unlinkResource(this);
    }

    EventManager* loop;
    Endpoint endpoint;
    TcpServerOptions options;
    std::shared_ptr<detail::TcpHandlers> handlers;
    ErrorCallback acceptErrorCb;

    NativeHandle listenFd;
    IoWatcher watcher;
    Timer acceptLater;                 // resumes accepting after maxAcceptsPerEvent (TS-04) or an error (TS-10)
    int retryDelayMs;                  // wait after the next failed accept(); doubles up to kMaxRetryMs
    detail::Nanos lastExhaustedReport; // when running out of descriptors was last reported; 0: never
    int failAccepts;                   // test seam: accept() calls left to fail...
    int failAcceptError;               // ...with this error
    int reserveFd;                     // spare descriptor for the EMFILE technique (TS-05)
    std::unordered_map<std::uint64_t, TcpConnectionPtr> connections;
    detail::AliveFlag alive;
    EventLoopThreadPool* pool;
    TcpServer::LoopSelector selector;
    std::shared_ptr<HandOff> handOff;

    std::error_code start();
    void stopListening();
    void handleAccept();
    void newConnection(NativeHandle fd, const Endpoint& peer);
    void reportError(std::error_code ec);
    void reportExhausted(std::error_code ec);
    void retryAccept();
    int recoverFromFdExhaustion();
    void detachConnections();
    void handOffTo(EventManager& target, NativeHandle fd);
    void detachHandOff(bool closeConnections);
    std::size_t totalConnections() const { return connections.size() + handOff->count.load(std::memory_order_relaxed); }

    void connectionEstablished(const TcpConnectionPtr&) override {}
    void connectFailed(const TcpConnectionPtr&, std::error_code) override {}
    void connectionClosed(const TcpConnectionPtr& conn, std::error_code) override { connections.erase(conn->id()); }
    // A connection on this loop is leaving for another (TC-11): it joins the
    // handed-off connections, which any loop may close or forget.
    void connectionMoving(const std::shared_ptr<TcpConnectionImpl>& conn, EventManager&) override {
        connections.erase(conn->id_);
        handOff->count.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(handOff->mutex);
            HandOff::Entry entry = {conn};
            handOff->connections[conn->id_] = entry;
        }
        conn->owner_ = handOff.get();
        conn->ownerKeepAlive_ = handOff;
    }

    void onLoopDestroyed() override {
        // Connections are loop resources of their own and close themselves;
        // handed-off ones live on other loops and stay open.
        detachHandOff(false);
        stopListening();
        acceptLater.cancel();
        loop = nullptr;
    }
};

std::error_code TcpServer::Impl::start() {
    if (loop == nullptr) return make_error_code(error::no_event_manager);
    if (listenFd != kInvalidHandle) return make_error_code(error::already_started);

    std::error_code ec;
    NativeHandle fd = detail::openSocket(detail::familyOf(endpoint), SOCK_STREAM, IPPROTO_TCP, ec);
    if (ec) return ec;

    struct Closer {
        NativeHandle* fd;
        ~Closer() {
            if (fd) detail::closeSocket(*fd);
        }
    } closer = {&fd};

#if !defined(PULSE_PLATFORM_WINDOWS)
    // On Windows SO_REUSEADDR lets another process steal the port: skip it.
    if (options.reuseAddress && (ec = detail::setOption(fd, SOL_SOCKET, SO_REUSEADDR, 1))) return ec;
#endif
    if (options.reusePort) {
#if defined(SO_REUSEPORT)
        if ((ec = detail::setOption(fd, SOL_SOCKET, SO_REUSEPORT, 1))) return ec;
#else
        return make_error_code(error::not_supported);
#endif
    }
    if (endpoint.isV6() && options.v6Only >= 0 &&
        (ec = detail::setOption(fd, IPPROTO_IPV6, IPV6_V6ONLY, options.v6Only ? 1 : 0)))
        return ec;
    // Buffer sizes must be in place before the handshake (the window scale
    // is fixed then); accepted sockets inherit them from the listener.
    if (options.connection.receiveBufferSize > 0 &&
        (ec = detail::setOption(fd, SOL_SOCKET, SO_RCVBUF, options.connection.receiveBufferSize)))
        return ec;
    if (options.connection.sendBufferSize > 0 &&
        (ec = detail::setOption(fd, SOL_SOCKET, SO_SNDBUF, options.connection.sendBufferSize)))
        return ec;
    if ((ec = detail::bindSocket(fd, endpoint))) return ec;
#if defined(PULSE_PLATFORM_WINDOWS)
    if (::listen(static_cast<SOCKET>(fd), options.backlog > 0 ? options.backlog : SOMAXCONN) != 0)
#else
    if (::listen(fd, options.backlog > 0 ? options.backlog : SOMAXCONN) != 0)
#endif
        return detail::lastSocketError();

    ec = watcher.start(fd, IoEvents::Readable | IoEvents::EdgeTriggered, [this](unsigned) { handleAccept(); });
    if (ec) return ec;

    closer.fd = nullptr;
    listenFd = fd;
#if defined(PULSE_PLATFORM_POSIX)
    if (reserveFd < 0) reserveFd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
#endif
    PULSE_LOG(Info, "server", "listening on %s%s", detail::localEndpoint(fd, ec).toString().c_str(),
              pool ? " (connections handed to a loop pool)" : "");
    // A connection may already be waiting: edge-triggered registration
    // reports it, but accept on the next iteration either way.
    return std::error_code();
}

void TcpServer::Impl::stopListening() {
    if (listenFd != kInvalidHandle) {
        std::error_code ec;
        PULSE_LOG(Info, "server", "stopped listening on %s", detail::localEndpoint(listenFd, ec).toString().c_str());
    }
    watcher.stop();
    acceptLater.cancel();
    detail::closeSocket(listenFd);
    listenFd = kInvalidHandle;
#if defined(PULSE_PLATFORM_POSIX)
    if (reserveFd >= 0) ::close(reserveFd);
    reserveFd = -1;
#endif
}

void TcpServer::Impl::handleAccept() {
    detail::AliveGuard guard(alive);
    std::size_t attempts = 0; // failures count too, so a flood cannot hold the loop here
    while (listenFd != kInvalidHandle) {
        if (options.maxAcceptsPerEvent != 0 && attempts >= options.maxAcceptsPerEvent) {
            // Yield to other handles; resume in this iteration's timer phase.
            acceptLater.startAfter(std::chrono::nanoseconds(0), [this] { handleAccept(); });
            return;
        }
        ++attempts;
        std::error_code ec;
        Endpoint peer;
        // The peer's address is only needed up front by a loop selector.
        NativeHandle fd = kInvalidHandle;
        if (failAccepts > 0) {
            --failAccepts;
            ec = std::error_code(failAcceptError, std::system_category());
        } else {
            fd = detail::acceptSocket(listenFd, selector ? &peer : nullptr, ec);
        }
        if (fd != kInvalidHandle) {
            retryDelayMs = kFirstRetryMs;
            newConnection(fd, peer);
            if (!guard.alive) return;
            continue;
        }
        if (detail::wouldBlock(ec)) {
            watcher.rearm(IoEvents::Readable);
            return;
        }
#if defined(PULSE_PLATFORM_POSIX)
        if (ec.value() == EMFILE || ec.value() == ENFILE) {
            reportExhausted(ec);
            if (!guard.alive) return;
            if (listenFd == kInvalidHandle) return;
            const int recovered = recoverFromFdExhaustion();
            if (recovered > 0) continue;
            // The backlog is empty: wait for the next connection. Without the
            // rearm, backends that suspend a reported direction (poll, AFD)
            // would never report the listener again.
            if (recovered == 0) watcher.rearm(IoEvents::Readable);
            else retryAccept(); // the pending connection is still there
            return;
        }
        if (ec.value() == ECONNABORTED || ec.value() == EPROTO || ec.value() == EINTR) continue;
#else
        if (ec.value() == WSAECONNRESET) continue;
#endif
        // ENOBUFS, ENOMEM, a network error of the pending connection...: the
        // backlog may hold connections no further event will announce.
        reportError(ec);
        if (guard.alive) retryAccept();
        return;
    }
}

// TS-10: try again after a delay instead of waiting for an event.
void TcpServer::Impl::retryAccept() {
    if (listenFd == kInvalidHandle) return; // stopped from the error callback
    acceptLater.startAfter(std::chrono::milliseconds(retryDelayMs), [this] { handleAccept(); });
    retryDelayMs = retryDelayMs * 2 < kMaxRetryMs ? retryDelayMs * 2 : kMaxRetryMs;
}

// Each connection refused for want of a descriptor fails once: under load,
// reporting every one would cost more than refusing it.
void TcpServer::Impl::reportExhausted(std::error_code ec) {
    const detail::Nanos now = detail::nowNs();
    if (lastExhaustedReport != 0 && now - lastExhaustedReport < kExhaustedReportInterval) return;
    lastExhaustedReport = now;
    reportError(ec);
}

// TS-05: free the reserve descriptor, accept the pending connection and close
// it at once (the peer sees a reset rather than hanging in the backlog), then
// take the reserve back. Without this an edge-triggered listener would stall.
// Returns 1 if a connection was dropped, 0 if none was waiting, -1 if there
// is no reserve to free.
int TcpServer::Impl::recoverFromFdExhaustion() {
#if defined(PULSE_PLATFORM_POSIX)
    if (reserveFd < 0) return -1;
    ::close(reserveFd);
    reserveFd = -1;
    std::error_code ec;
    NativeHandle fd = detail::acceptSocket(listenFd, nullptr, ec);
    if (fd != kInvalidHandle) detail::closeSocket(fd);
    reserveFd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd != kInvalidHandle) return 1;
    return detail::wouldBlock(ec) ? 0 : -1;
#else
    return -1;
#endif
}

void TcpServer::Impl::newConnection(NativeHandle fd, const Endpoint& peer) {
    if (options.maxConnections != 0 && totalConnections() >= options.maxConnections) {
        detail::closeSocket(fd); // TS-06
        reportError(make_error_code(error::too_many_connections));
        return;
    }
    EventManager* target = nullptr;
    if (selector) {
        detail::AliveGuard guard(alive);
        target = selector(peer); // TS-09
        if (!guard.alive) {
            detail::closeSocket(fd);
            return;
        }
    }
    if (target == nullptr && pool) target = &pool->next(); // TS-07
    if (target != nullptr && target != loop) {
        handOffTo(*target, fd);
        return;
    }
    std::shared_ptr<TcpConnectionImpl> conn = std::make_shared<TcpConnectionImpl>(
        *loop, fd, TcpState::Connected, options.connection, handlers, static_cast<detail::TcpOwner*>(this));
    std::error_code ec = conn->start();
    if (ec) {
        conn->closeSilently();
        reportError(ec);
        return;
    }
    TcpConnectionPtr ptr = conn;
    connections[conn->id_] = ptr;
    PULSE_LOG(Debug, "server", "#%llu accepted from %s", static_cast<unsigned long long>(conn->id_),
              conn->peer_.toString().c_str());
    if (handOff->acceptCb) {
        detail::AliveGuard guard(alive);
        const bool keep = handOff->acceptCb(ptr);
        if (!guard.alive) return;
        if (!keep && conn->state_ != TcpState::Disconnected) {
            conn->detachOwner();
            conn->closeSilently();
            connections.erase(conn->id_);
        }
    }
}

// TS-07: create the connection on `target`'s thread, so everything about it
// (registration, callbacks, timers) happens there.
void TcpServer::Impl::handOffTo(EventManager& target, NativeHandle fd) {
    handOff->count.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<PendingSocket> pending = std::make_shared<PendingSocket>(fd, handOff);
    std::shared_ptr<detail::TcpHandlers> sharedHandlers = handlers;
    const TcpConnectionOptions connectionOptions = options.connection;
    target.post([pending, sharedHandlers, connectionOptions] {
        EventManager& here = *EventManager::current();
        std::shared_ptr<HandOff> h = pending->handOff;
        std::shared_ptr<TcpConnectionImpl> conn =
            std::make_shared<TcpConnectionImpl>(here, pending->release(), TcpState::Connected, connectionOptions,
                                                sharedHandlers, static_cast<detail::TcpOwner*>(h.get()));
        conn->ownerKeepAlive_ = h;
        std::error_code ec = conn->start();
        {
            std::lock_guard<std::mutex> lock(h->mutex);
            if (ec || h->detached) {
                conn->detachOwner();
                conn->closeSilently();
                h->count.fetch_sub(1, std::memory_order_relaxed);
                // Report on the server's loop; it outlives the server, which
                // sets `detached` before going away.
                if (ec && !h->detached)
                    h->base->post([h, ec] {
                        if (h->server) static_cast<TcpServer::Impl*>(h->server)->reportError(ec);
                    });
                return;
            }
            HandOff::Entry entry = {conn};
            h->connections[conn->id_] = entry;
        }
        PULSE_LOG(Debug, "server", "#%llu accepted from %s, on a pool loop", static_cast<unsigned long long>(conn->id_),
                  conn->peer_.toString().c_str());
        if (h->acceptCb) {
            TcpConnectionPtr ptr = conn;
            const bool keep = h->acceptCb(ptr);
            if (!keep && conn->state_ != TcpState::Disconnected) {
                conn->detachOwner();
                conn->closeSilently();
                h->forget(conn->id_);
            }
        }
    });
}

// The server or its loop is going away: stop reporting to it. With
// `closeConnections` (the server is destroyed), close handed-off
// connections on their own loops, like detachConnections() does here.
void TcpServer::Impl::detachHandOff(bool closeConnections) {
    std::vector<HandOff::Entry> list;
    {
        std::lock_guard<std::mutex> lock(handOff->mutex);
        handOff->detached = true;
        handOff->server = nullptr;
        if (closeConnections) {
            for (std::unordered_map<std::uint64_t, HandOff::Entry>::iterator it = handOff->connections.begin();
                 it != handOff->connections.end(); ++it)
                list.push_back(it->second);
            handOff->connections.clear();
        }
    }
    for (std::size_t i = 0; i < list.size(); ++i) {
        TcpConnectionPtr c = list[i].conn;
        detail::postToConnection(c, [c] {
            TcpConnectionImpl& ci = detail::impl(*c);
            ci.detachOwner();
            ci.closeSilently();
        });
    }
}

void TcpServer::Impl::reportError(std::error_code ec) {
    PULSE_LOG(Warn, "server", "accept on %s: %s", endpoint.toString().c_str(), ec.message().c_str());
    if (acceptErrorCb) acceptErrorCb(ec);
}

void TcpServer::Impl::detachConnections() {
    std::vector<TcpConnectionPtr> list;
    list.reserve(connections.size());
    for (std::unordered_map<std::uint64_t, TcpConnectionPtr>::iterator it = connections.begin();
         it != connections.end(); ++it)
        list.push_back(it->second);
    connections.clear();
    for (std::size_t i = 0; i < list.size(); ++i) {
        TcpConnectionImpl& c = detail::impl(*list[i]);
        c.detachOwner();
        c.closeSilently();
    }
}

// ---------------------------------------------------------------------------

TcpServer::TcpServer(EventManager& loop, const Endpoint& listenOn, const TcpServerOptions& options)
    : impl_(new Impl(loop, listenOn, options)) {}

void detail::TcpServerAccess::failAccepts(TcpServer& server, int count, int error) {
    server.impl_->failAccepts = count;
    server.impl_->failAcceptError = error;
}

TcpServer::~TcpServer() { delete impl_; }

void TcpServer::onAccept(AcceptCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handOff->acceptCb = std::move(cb);
}
void TcpServer::setLoopPool(EventLoopThreadPool& pool) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->pool = &pool;
}
void TcpServer::setLoopSelector(LoopSelector selector) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->selector = std::move(selector);
}
void TcpServer::onData(TcpDataCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onData = std::move(cb);
}
void TcpServer::onWriteComplete(TcpConnectionCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onWriteComplete = std::move(cb);
}
void TcpServer::onHighWatermark(TcpHighWatermarkCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onHighWatermark = std::move(cb);
}
void TcpServer::onPeerShutdown(TcpConnectionCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onPeerShutdown = std::move(cb);
}
void TcpServer::onClose(TcpCloseCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onClose = std::move(cb);
}
void TcpServer::onAcceptError(ErrorCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->acceptErrorCb = std::move(cb);
}

std::error_code TcpServer::start() {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->start();
}
void TcpServer::stop() {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->stopListening();
}

void TcpServer::closeAll() {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    std::vector<TcpConnectionPtr> list;
    for (std::unordered_map<std::uint64_t, TcpConnectionPtr>::iterator it = impl_->connections.begin();
         it != impl_->connections.end(); ++it)
        list.push_back(it->second);
    for (std::size_t i = 0; i < list.size(); ++i) list[i]->close();

    // Handed-off connections close on their own loops.
    std::vector<HandOff::Entry> remote;
    {
        std::lock_guard<std::mutex> lock(impl_->handOff->mutex);
        for (std::unordered_map<std::uint64_t, HandOff::Entry>::iterator it = impl_->handOff->connections.begin();
             it != impl_->handOff->connections.end(); ++it)
            remote.push_back(it->second);
    }
    for (std::size_t i = 0; i < remote.size(); ++i) {
        TcpConnectionPtr c = remote[i].conn;
        detail::postToConnection(c, [c] { c->close(); });
    }
}

bool TcpServer::listening() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->listenFd != kInvalidHandle;
}

Endpoint TcpServer::localEndpoint() const {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    if (impl_->listenFd == kInvalidHandle) return impl_->endpoint;
    std::error_code ec;
    return detail::localEndpoint(impl_->listenFd, ec);
}

std::size_t TcpServer::connectionCount() const noexcept { return impl_->totalConnections(); }

} // namespace pulse
