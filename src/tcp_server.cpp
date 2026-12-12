#include "pulsenet/tcp_server.h"
#include "pulsenet/error.h"

#include "detail/sys.h"
#include "detail/tcp_impl.h"

#include <unordered_map>
#include <utility>
#include <vector>

#if defined(PULSE_PLATFORM_POSIX)
#  include <cerrno>
#  include <fcntl.h>
#endif

namespace pulse {

using detail::TcpConnectionImpl;

struct TcpServer::Impl : detail::TcpOwner, detail::LoopResource {
    Impl(EventManager& eventManager, const Endpoint& listenOn, const TcpServerOptions& serverOptions)
        : loop(&eventManager), endpoint(listenOn), options(serverOptions),
          handlers(std::make_shared<detail::TcpHandlers>()), listenFd(kInvalidHandle), watcher(eventManager),
          acceptLater(eventManager), reserveFd(-1) {
        detail::LoopAccess::impl(eventManager).linkResource(this);
    }

    ~Impl() override {
        stopListening();
        detachConnections();
        if (loop) detail::LoopAccess::impl(*loop).unlinkResource(this);
    }

    EventManager* loop;
    Endpoint endpoint;
    TcpServerOptions options;
    std::shared_ptr<detail::TcpHandlers> handlers;
    AcceptCallback acceptCb;
    ErrorCallback acceptErrorCb;

    NativeHandle listenFd;
    IoWatcher watcher;
    Timer acceptLater; // resumes accepting after maxAcceptsPerEvent (TS-04)
    int reserveFd;     // spare descriptor for the EMFILE technique (TS-05)
    std::unordered_map<std::uint64_t, TcpConnectionPtr> connections;
    detail::AliveFlag alive;

    std::error_code start();
    void stopListening();
    void handleAccept();
    void newConnection(NativeHandle fd);
    void reportError(std::error_code ec);
    bool recoverFromFdExhaustion();
    void detachConnections();

    void connectionEstablished(const TcpConnectionPtr&) override {}
    void connectFailed(const TcpConnectionPtr&, std::error_code) override {}
    void connectionClosed(const TcpConnectionPtr& conn, std::error_code) override { connections.erase(conn->id()); }

    void onLoopDestroyed() override {
        // Connections are loop resources of their own and close themselves.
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
    // A connection may already be waiting: edge-triggered registration
    // reports it, but accept on the next iteration either way.
    return std::error_code();
}

void TcpServer::Impl::stopListening() {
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
    std::size_t accepted = 0;
    while (listenFd != kInvalidHandle) {
        if (options.maxAcceptsPerEvent != 0 && accepted >= options.maxAcceptsPerEvent) {
            // Yield to other handles; resume in this iteration's timer phase.
            acceptLater.startAfter(std::chrono::nanoseconds(0), [this] { handleAccept(); });
            return;
        }
        std::error_code ec;
        NativeHandle fd = detail::acceptSocket(listenFd, nullptr, ec);
        if (fd != kInvalidHandle) {
            ++accepted;
            newConnection(fd);
            if (!guard.alive) return;
            continue;
        }
        if (detail::wouldBlock(ec)) {
            watcher.rearm(IoEvents::Readable);
            return;
        }
#if defined(PULSE_PLATFORM_POSIX)
        if (ec.value() == EMFILE || ec.value() == ENFILE) {
            reportError(ec);
            if (!guard.alive) return;
            if (!recoverFromFdExhaustion()) return;
            continue;
        }
        if (ec.value() == ECONNABORTED || ec.value() == EPROTO || ec.value() == EINTR) continue;
#else
        if (ec.value() == WSAECONNRESET) continue;
#endif
        reportError(ec);
        return;
    }
}

// TS-05: free the reserve descriptor, accept the pending connection and close
// it at once (the peer sees a reset rather than hanging in the backlog), then
// take the reserve back. Without this an edge-triggered listener would stall.
bool TcpServer::Impl::recoverFromFdExhaustion() {
#if defined(PULSE_PLATFORM_POSIX)
    if (reserveFd < 0) return false;
    ::close(reserveFd);
    reserveFd = -1;
    std::error_code ec;
    NativeHandle fd = detail::acceptSocket(listenFd, nullptr, ec);
    if (fd != kInvalidHandle) detail::closeSocket(fd);
    reserveFd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    return fd != kInvalidHandle;
#else
    return false;
#endif
}

void TcpServer::Impl::newConnection(NativeHandle fd) {
    if (options.maxConnections != 0 && connections.size() >= options.maxConnections) {
        detail::closeSocket(fd); // TS-06
        reportError(make_error_code(error::too_many_connections));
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
    if (acceptCb) {
        detail::AliveGuard guard(alive);
        const bool keep = acceptCb(ptr);
        if (!guard.alive) return;
        if (!keep && conn->state_ != TcpState::Disconnected) {
            conn->detachOwner();
            conn->closeSilently();
            connections.erase(conn->id_);
        }
    }
}

void TcpServer::Impl::reportError(std::error_code ec) {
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

TcpServer::~TcpServer() { delete impl_; }

void TcpServer::onAccept(AcceptCallback cb) { impl_->acceptCb = std::move(cb); }
void TcpServer::onData(TcpDataCallback cb) { impl_->handlers->onData = std::move(cb); }
void TcpServer::onWriteComplete(TcpConnectionCallback cb) { impl_->handlers->onWriteComplete = std::move(cb); }
void TcpServer::onHighWatermark(TcpHighWatermarkCallback cb) { impl_->handlers->onHighWatermark = std::move(cb); }
void TcpServer::onPeerShutdown(TcpConnectionCallback cb) { impl_->handlers->onPeerShutdown = std::move(cb); }
void TcpServer::onClose(TcpCloseCallback cb) { impl_->handlers->onClose = std::move(cb); }
void TcpServer::onAcceptError(ErrorCallback cb) { impl_->acceptErrorCb = std::move(cb); }

std::error_code TcpServer::start() { return impl_->start(); }
void TcpServer::stop() { impl_->stopListening(); }

void TcpServer::closeAll() {
    std::vector<TcpConnectionPtr> list;
    for (std::unordered_map<std::uint64_t, TcpConnectionPtr>::iterator it = impl_->connections.begin();
         it != impl_->connections.end(); ++it)
        list.push_back(it->second);
    for (std::size_t i = 0; i < list.size(); ++i) list[i]->close();
}

bool TcpServer::listening() const noexcept { return impl_->listenFd != kInvalidHandle; }

Endpoint TcpServer::localEndpoint() const {
    if (impl_->listenFd == kInvalidHandle) return impl_->endpoint;
    std::error_code ec;
    return detail::localEndpoint(impl_->listenFd, ec);
}

std::size_t TcpServer::connectionCount() const noexcept { return impl_->connections.size(); }

} // namespace pulse
