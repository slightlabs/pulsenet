#include "pulsenet/tcp_client.h"
#include "pulsenet/error.h"

#include "detail/log.h"
#include "detail/thread_check.h"
#include "detail/sys.h"
#include "detail/tcp_impl.h"

#include <algorithm>
#include <chrono>
#include <random>
#include <utility>

namespace pulse {

using detail::TcpConnectionImpl;

struct TcpClient::Impl : detail::TcpOwner, detail::LoopResource {
    // The client's reconnect logic runs on its own loop: its connection stays there (TC-11).
    bool canMove() const override { return false; }

    Impl(EventManager& eventManager, const std::vector<Endpoint>& endpoints, const TcpClientOptions& clientOptions)
        : loop(&eventManager), remotes(endpoints), next(0), current(0), options(clientOptions),
          handlers(std::make_shared<detail::TcpHandlers>()), wantConnected(false), retryTimer(eventManager),
          connectTimer(eventManager), delay(clientOptions.reconnect.initialDelay),
          rng(static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count())) {
        if (remotes.empty()) remotes.push_back(Endpoint());
        detail::LoopAccess::impl(eventManager).linkResource(this);
    }

    ~Impl() override {
        wantConnected = false;
        dropConnection();
        if (loop) detail::LoopAccess::impl(*loop).unlinkResource(this);
    }

    EventManager* loop;
    std::vector<Endpoint> remotes;
    std::size_t next;    // endpoint for the next attempt
    std::size_t current; // endpoint of the current attempt
    TcpClientOptions options;
    std::shared_ptr<detail::TcpHandlers> handlers;
    TcpConnectionCallback connectCb;
    ErrorCallback connectErrorCb;

    bool wantConnected; // connect() called and not disconnect()
    std::shared_ptr<TcpConnectionImpl> conn;
    Timer retryTimer;   // back-off, and deferred reporting of immediate failures
    Timer connectTimer; // TL-02
    std::chrono::milliseconds delay;
    std::minstd_rand rng;
    detail::AliveFlag alive;

    void attempt();
    void failed(std::error_code ec);
    void scheduleRetry();
    void dropConnection();

    void connectionEstablished(const TcpConnectionPtr& c) override {
        connectTimer.cancel();
        delay = options.reconnect.initialDelay;
        if (connectCb) connectCb(c);
    }

    void connectFailed(const TcpConnectionPtr&, std::error_code ec) override {
        conn.reset();
        failed(ec);
    }

    void connectionClosed(const TcpConnectionPtr&, std::error_code) override {
        conn.reset();
        if (wantConnected && options.reconnect.enabled) {
            scheduleRetry();
        } else {
            wantConnected = false;
        }
    }

    void onLoopDestroyed() override {
        // An established connection closes itself (its onClose fires).
        wantConnected = false;
        if (conn && conn->state_ == TcpState::Connecting) {
            conn->detachOwner();
            conn->closeSilently();
        }
        conn.reset();
        retryTimer.cancel();
        connectTimer.cancel();
        loop = nullptr;
    }
};

void TcpClient::Impl::attempt() {
    if (loop == nullptr) return;
    current = next;
    next = (next + 1) % remotes.size();
    const Endpoint& remote = remotes[current];

    std::error_code ec;
    NativeHandle fd = detail::openSocket(detail::familyOf(remote), SOCK_STREAM, IPPROTO_TCP, ec);
    // Before connect(): the window scale is fixed during the handshake.
    if (!ec && options.connection.receiveBufferSize > 0)
        ec = detail::setOption(fd, SOL_SOCKET, SO_RCVBUF, options.connection.receiveBufferSize);
    if (!ec && options.connection.sendBufferSize > 0)
        ec = detail::setOption(fd, SOL_SOCKET, SO_SNDBUF, options.connection.sendBufferSize);
    if (!ec && options.bindLocal) {
        ec = detail::bindSocket(fd, options.localEndpoint);
    }
    if (!ec) {
        ec = detail::connectSocket(fd, remote);
        if (detail::connectInProgress(ec)) ec.clear();
    }
    if (ec) {
        detail::closeSocket(fd);
        // Report on the loop, never inside connect() (TL-01).
        retryTimer.startAfter(std::chrono::nanoseconds(0), [this, ec] { failed(ec); });
        return;
    }

    conn = std::make_shared<TcpConnectionImpl>(*loop, fd, TcpState::Connecting, options.connection, handlers,
                                               static_cast<detail::TcpOwner*>(this));
    conn->peer_ = remote;
    ec = conn->start();
    if (ec) {
        conn->detachOwner();
        conn->closeSilently();
        conn.reset();
        retryTimer.startAfter(std::chrono::nanoseconds(0), [this, ec] { failed(ec); });
        return;
    }
    if (options.connectTimeout.count() > 0) {
        connectTimer.startAfter(options.connectTimeout, [this] {
            if (conn && conn->state_ == TcpState::Connecting)
                conn->failConnect(make_error_code(error::connect_timeout));
        });
    }
}

void TcpClient::Impl::failed(std::error_code ec) {
    connectTimer.cancel();
    PULSE_LOG(Info, "client", "connect to %s failed: %s", remotes[current].toString().c_str(), ec.message().c_str());
    if (connectErrorCb) {
        detail::AliveGuard guard(alive);
        connectErrorCb(ec);
        if (!guard.alive) return;
    }
    if (conn) return; // connect() was called again from the callback
    if (wantConnected && options.reconnect.enabled) {
        scheduleRetry();
    } else {
        wantConnected = false;
    }
}

void TcpClient::Impl::scheduleRetry() {
    if (loop == nullptr) return;
    // Exponential back-off with jitter (TL-04).
    double ms = static_cast<double>(delay.count());
    const double jitter = std::max(0.0, std::min(1.0, options.reconnect.jitter));
    if (jitter > 0) {
        std::uniform_real_distribution<double> dist(1.0 - jitter, 1.0 + jitter);
        ms *= dist(rng);
    }
    const double grown = static_cast<double>(delay.count()) * std::max(1.0, options.reconnect.multiplier);
    delay = std::chrono::milliseconds(
        static_cast<long long>(std::min(grown, static_cast<double>(options.reconnect.maxDelay.count()))));
    PULSE_LOG(Info, "client", "reconnecting in %lld ms (to %s)", static_cast<long long>(ms),
              remotes[next].toString().c_str());
    retryTimer.startAfter(std::chrono::milliseconds(static_cast<long long>(ms)), [this] {
        if (wantConnected && !conn) attempt();
    });
}

void TcpClient::Impl::dropConnection() {
    retryTimer.cancel();
    connectTimer.cancel();
    if (conn) {
        std::shared_ptr<TcpConnectionImpl> c = conn;
        conn.reset();
        c->detachOwner();
        c->closeSilently();
    }
}

// ---------------------------------------------------------------------------

TcpClient::TcpClient(EventManager& loop, const Endpoint& remote, const TcpClientOptions& options)
    : impl_(new Impl(loop, std::vector<Endpoint>(1, remote), options)) {}

TcpClient::TcpClient(EventManager& loop, const std::vector<Endpoint>& remotes, const TcpClientOptions& options)
    : impl_(new Impl(loop, remotes, options)) {}

TcpClient::~TcpClient() { delete impl_; }

void TcpClient::onConnect(TcpConnectionCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->connectCb = std::move(cb);
}
void TcpClient::onConnectError(ErrorCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->connectErrorCb = std::move(cb);
}
void TcpClient::onData(TcpDataCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onData = std::move(cb);
}
void TcpClient::onWriteComplete(TcpConnectionCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onWriteComplete = std::move(cb);
}
void TcpClient::onHighWatermark(TcpHighWatermarkCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onHighWatermark = std::move(cb);
}
void TcpClient::onPeerShutdown(TcpConnectionCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onPeerShutdown = std::move(cb);
}
void TcpClient::onClose(TcpCloseCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->handlers->onClose = std::move(cb);
}

void TcpClient::connect() {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    Impl& im = *impl_;
    if (im.loop == nullptr) return;
    im.wantConnected = true;
    if (im.conn || im.retryTimer.active()) return; // already connecting, connected or waiting to retry
    im.delay = im.options.reconnect.initialDelay;
    im.attempt();
}

void TcpClient::disconnect() {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    Impl& im = *impl_;
    im.wantConnected = false;
    im.retryTimer.cancel();
    im.connectTimer.cancel();
    if (!im.conn) return;
    if (im.conn->state_ == TcpState::Connecting) {
        im.dropConnection();
    } else {
        std::shared_ptr<TcpConnectionImpl> c = im.conn;
        c->close(); // fires onClose; connectionClosed() clears conn and does not retry
    }
}

TcpConnectionPtr TcpClient::connection() const {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    if (impl_->conn && impl_->conn->state_ != TcpState::Connecting) return impl_->conn;
    return TcpConnectionPtr();
}

bool TcpClient::connected() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->conn && impl_->conn->state_ == TcpState::Connected;
}

Endpoint TcpClient::remoteEndpoint() const {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->remotes[impl_->current];
}

} // namespace pulse
