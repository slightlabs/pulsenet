#include "detail/tcp_impl.h"
#include "detail/thread_check.h"

#include "pulsenet/error.h"

#include "detail/log.h"
#include "detail/sys.h"

#include <atomic>
#include <cstring>
#include <utility>

namespace pulse {
namespace detail {

namespace {

std::atomic<std::uint64_t> nextConnectionId(1);

const std::size_t kMaxIov = 64;
const std::size_t kCoalesceLimit = 64 * 1024; // append small sends to the last chunk up to this size
const std::size_t kExtraRead = 64 * 1024;     // stack overflow area for one scatter read
const std::size_t kMaxSpare = 4;

} // namespace

TcpConnectionImpl::TcpConnectionImpl(EventManager& eventManager, NativeHandle fd, TcpState initial,
                                     const TcpConnectionOptions& options, std::shared_ptr<TcpHandlers> handlers,
                                     TcpOwner* owner)
    : loop_(&eventManager), linkedTo_(nullptr), id_(nextConnectionId.fetch_add(1, std::memory_order_relaxed)),
      state_(initial), fd_(fd), watcher_(new IoWatcher(eventManager)), options_(options), input_(4096), frontOffset_(0),
      queued_(0), shared_(std::move(handlers)), owner_(owner), readPaused_(false), readScheduled_(false),
      peerShutdown_(false), shutdownRequested_(false), writeShutdown_(false), writeCompletePending_(false),
      redeliver_(false), moving_(false), moveTarget_(nullptr), lastActivity_(0), bytesReceived_(0), bytesSent_(0) {
    linkTo(eventManager);
}

TcpConnectionImpl::~TcpConnectionImpl() {
    releaseSocket();
    unlink();
}

void TcpConnectionImpl::linkTo(EventManager& target) {
    LoopAccess::impl(target).linkResource(this);
    linkedTo_ = &target;
}

void TcpConnectionImpl::unlink() {
    if (linkedTo_ == nullptr) return;
    LoopAccess::impl(*linkedTo_).unlinkResource(this);
    linkedTo_ = nullptr;
}

namespace {

// A task for one connection that runs on whichever loop the connection
// lives on when the task is due: if it reaches a loop the connection has
// left, it is passed on (TC-11).
struct RoutedTask {
    std::shared_ptr<TcpConnectionImpl> conn;
    Task task;

    void operator()() {
        EventManager* home = conn->home();
        if (home == nullptr) return; // the loop is gone
        if (home != EventManager::current()) {
            RoutedTask next = {std::move(conn), std::move(task)};
            home->post(std::move(next));
            return;
        }
        task();
    }
};

struct AdoptTask {
    std::shared_ptr<TcpConnectionImpl> conn;
    TcpConnectionCallback onMoved;
    void operator()() { conn->adopt(std::move(onMoved)); }
};

} // namespace

void TcpConnectionImpl::post(Task task) {
    EventManager* where = home();
    if (where == nullptr) return;
    RoutedTask routed = {std::static_pointer_cast<TcpConnectionImpl>(self()), std::move(task)};
    where->post(std::move(routed));
}

std::error_code TcpConnectionImpl::start() {
    if (home() == nullptr) return make_error_code(error::no_event_manager);
    std::error_code ec;
    if (state_ == TcpState::Connected) {
        ec = applyOptions();
        if (ec) return ec;
        local_ = ::pulse::detail::localEndpoint(fd_, ec);
        peer_ = ::pulse::detail::peerEndpoint(fd_, ec);
        ec.clear();
    }
    // Registered once for both directions, edge-triggered (PF-02): no
    // system call is needed later to turn write interest on or off.
    ec = watcher_->start(fd_, IoEvents::Readable | IoEvents::Writable | IoEvents::EdgeTriggered,
                         [this](unsigned events) { handleEvents(events); });
    if (ec) return ec;
    if (state_ == TcpState::Connected && options_.idleTimeout.count() > 0) {
        touch();
        armIdleTimer(std::chrono::duration_cast<std::chrono::nanoseconds>(options_.idleTimeout).count());
    }
    return std::error_code();
}

std::error_code TcpConnectionImpl::applyOptions() {
    std::error_code ec;
    if (options_.noDelay) ec = setOption(fd_, IPPROTO_TCP, TCP_NODELAY, 1);
    // Buffer sizes were set by the listener or before connect(), ahead of
    // the handshake, so the advertised window never shrinks.
    if (!ec && options_.keepAlive.enabled) ec = applyKeepAlive(fd_, options_.keepAlive);
    return ec;
}

void TcpConnectionImpl::handleEvents(unsigned events) {
    TcpConnectionPtr guard = self(); // a callback may drop the last outside reference
    if (state_ == TcpState::Connecting) {
        handleConnectResult(events);
        return;
    }
    if (state_ == TcpState::Disconnected) return;
    if (events & (IoEvents::Readable | IoEvents::Hangup | IoEvents::Error))
        handleRead((events & (IoEvents::Hangup | IoEvents::Error)) != 0);
    if (state_ != TcpState::Disconnected && (events & (IoEvents::Writable | IoEvents::Error))) handleWrite();
}

void TcpConnectionImpl::handleConnectResult(unsigned events) {
    std::error_code ec = socketError(fd_);
    if (!ec && !(events & IoEvents::Writable)) {
        if (!(events & (IoEvents::Error | IoEvents::Hangup))) return; // not decided yet
        ec = std::make_error_code(std::errc::connection_refused);
    }
    if (!ec) {
        // Getting the peer name proves the connection is really established.
        peer_ = ::pulse::detail::peerEndpoint(fd_, ec);
    }
    if (ec) {
        failConnect(ec);
        return;
    }
    local_ = ::pulse::detail::localEndpoint(fd_, ec);
    ec = applyOptions();
    if (ec) {
        failConnect(ec);
        return;
    }
    state_ = TcpState::Connected;
    if (options_.idleTimeout.count() > 0) {
        touch();
        armIdleTimer(std::chrono::duration_cast<std::chrono::nanoseconds>(options_.idleTimeout).count());
    }
    TcpConnectionPtr guard = self();
    if (owner_) owner_->connectionEstablished(guard);
    if (state_ == TcpState::Connected && (events & (IoEvents::Readable | IoEvents::Hangup)))
        handleRead((events & IoEvents::Hangup) != 0);
}

void TcpConnectionImpl::failConnect(std::error_code ec) {
    if (state_ != TcpState::Connecting) return;
    TcpConnectionPtr guard = self();
    state_ = TcpState::Disconnected;
    releaseSocket();
    if (owner_) owner_->connectFailed(guard, ec);
}

// --- reading (PF-03, EM-11) ------------------------------------------------------

void TcpConnectionImpl::handleRead(bool untilBlocked) {
    if (readPaused_ || moving_ || peerShutdown_ || state_ == TcpState::Disconnected || state_ == TcpState::Connecting)
        return;
    TcpConnectionPtr guard = self();
    std::size_t total = 0;
    char extra[kExtraRead];

    for (;;) {
        if (input_.writable() < 1024) input_.ensureWritable(4096);
        const std::size_t room = input_.writable();
        IoVec vecs[2];
        setIoVec(vecs[0], input_.beginWrite(), room);
        setIoVec(vecs[1], extra, sizeof extra);

        std::error_code ec;
        const long n = readv(fd_, vecs, 2, ec);
        if (n > 0) {
            const std::size_t got = static_cast<std::size_t>(n);
            if (got <= room) {
                input_.hasWritten(got);
            } else {
                input_.hasWritten(room);
                input_.append(extra, got - room);
            }
            total += got;
            bytesReceived_ += got;
            PULSE_LOG(Trace, "tcp", "#%llu read %llu bytes", static_cast<unsigned long long>(id_),
                      static_cast<unsigned long long>(got));
            if (idleTimer_) touch();

            TcpDataCallback& cb = dataCallback();
            if (cb) {
                cb(guard, input_);
            } else {
                input_.retrieveAll(); // nobody listens: drop
            }
            // After moveTo() the socket is not read here again: the new loop
            // picks up what is left.
            if (state_ == TcpState::Disconnected || readPaused_ || moving_) return;
            // A short read means the socket is drained: later data raises a new
            // edge. But a FIN (or error) that arrived with this data raises no
            // further edge, so then keep reading until EOF or EAGAIN.
            if (got < room + sizeof extra && !untilBlocked) {
                watcher_->rearm(IoEvents::Readable);
                return;
            }
            if (total >= options_.maxReadPerEvent) {
                scheduleRead(); // let other handles run (EM-11)
                return;
            }
        } else if (n == 0) {
            handlePeerShutdown();
            return;
        } else {
            if (wouldBlock(ec)) {
                watcher_->rearm(IoEvents::Readable);
                return;
            }
            closeWithError(ec);
            return;
        }
    }
}

void TcpConnectionImpl::scheduleRead() {
    if (readScheduled_ || home() == nullptr) return;
    readScheduled_ = true;
    std::shared_ptr<TcpConnectionImpl> me = std::static_pointer_cast<TcpConnectionImpl>(self());
    post([me] {
        me->readScheduled_ = false;
        me->redeliverBuffered();
        me->handleRead(true); // the edge that announced this data is gone
    });
}

// After resumeRead(): bytes the handler left in the input buffer (it paused
// part-way, say between two frames) are offered again even if the socket
// has nothing new, or the peer has already shut down.
void TcpConnectionImpl::redeliverBuffered() {
    if (!redeliver_) return;
    redeliver_ = false;
    if (state_ == TcpState::Disconnected || state_ == TcpState::Connecting || readPaused_ || moving_ || input_.empty())
        return;
    TcpConnectionPtr guard = self();
    TcpDataCallback& cb = dataCallback();
    if (cb) cb(guard, input_);
}

void TcpConnectionImpl::scheduleWriteComplete() {
    if (writeCompletePending_ || home() == nullptr) return;
    writeCompletePending_ = true; // at most one notification in flight
    std::shared_ptr<TcpConnectionImpl> me = std::static_pointer_cast<TcpConnectionImpl>(self());
    post([me] {
        me->writeCompletePending_ = false;
        if (me->state_ != TcpState::Connected || me->queued_ != 0) return; // handleWrite() reports it then
        TcpConnectionCallback& cb = me->writeCompleteCallback();
        if (cb) cb(me);
    });
}

void TcpConnectionImpl::handlePeerShutdown() {
    peerShutdown_ = true;
    TcpConnectionPtr guard = self();
    TcpConnectionCallback& cb = peerShutdownCallback();
    if (cb) {
        cb(guard); // the user decides when to finish (TC-05)
        if (state_ != TcpState::Disconnected && writeShutdown_) closeWithError(std::error_code());
        return;
    }
    if (queued_ == 0 || writeShutdown_) {
        closeWithError(std::error_code());
    } else {
        // Finish sending what is queued, then close.
        shutdownRequested_ = true;
        if (state_ == TcpState::Connected) state_ = TcpState::Disconnecting;
    }
}

// --- writing (TC-02, TC-03, PF-03) -----------------------------------------------

std::error_code TcpConnectionImpl::sendParts(const ByteView* parts, std::size_t count, std::string* owned) {
    if (state_ != TcpState::Connected) return make_error_code(error::not_connected);

    std::size_t total = 0;
    for (std::size_t i = 0; i < count; ++i) total += parts[i].size();
    if (total == 0) return std::error_code();

    std::size_t written = 0;
    if (queued_ == 0) {
        // Nothing queued: write straight from the caller's memory.
        IoVec vecs[kMaxIov];
        int n = 0;
        for (std::size_t i = 0; i < count && n < static_cast<int>(kMaxIov); ++i) {
            if (parts[i].empty()) continue;
            setIoVec(vecs[n++], parts[i].data(), parts[i].size());
        }
        std::error_code ec;
        const long w = writev(fd_, vecs, n, ec);
        if (w < 0) {
            if (!wouldBlock(ec)) {
                closeWithError(ec);
                return ec;
            }
        } else {
            written = static_cast<std::size_t>(w);
            bytesSent_ += written;
            PULSE_LOG(Trace, "tcp", "#%llu wrote %llu of %llu bytes", static_cast<unsigned long long>(id_),
                      static_cast<unsigned long long>(written), static_cast<unsigned long long>(total));
            if (idleTimer_) touch();
        }
    }
    if (written == total) {
        // Never call back from inside send(): notify from the loop instead.
        if (writeCompleteCallback()) scheduleWriteComplete();
        return std::error_code();
    }

    const std::size_t before = queued_;
    if (owned != nullptr && count == 1 && queued_ == 0) {
        // Keep the caller's string: no copy (TC-03).
        output_.push_back(std::move(*owned));
        frontOffset_ = written;
        queued_ = total - written;
    } else {
        std::size_t skip = written;
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t size = parts[i].size();
            if (skip >= size) {
                skip -= size;
                continue;
            }
            enqueue(parts[i].data() + skip, size - skip);
            skip = 0;
        }
    }

    if (before == 0) watcher_->rearm(IoEvents::Writable); // wait for the socket to drain
    if (before < options_.highWatermark && queued_ >= options_.highWatermark && highWatermarkCallback()) {
        TcpConnectionPtr guard = self();
        highWatermarkCallback()(guard, queued_);
    }
    return std::error_code();
}

void TcpConnectionImpl::enqueue(const unsigned char* data, std::size_t size) {
    if (!output_.empty() && output_.back().size() < kCoalesceLimit) {
        output_.back().append(reinterpret_cast<const char*>(data), size);
    } else {
        if (!spare_.empty()) {
            output_.push_back(std::move(spare_.back()));
            spare_.pop_back();
            output_.back().assign(reinterpret_cast<const char*>(data), size);
        } else {
            output_.push_back(std::string(reinterpret_cast<const char*>(data), size));
        }
        if (output_.size() == 1) frontOffset_ = 0;
    }
    queued_ += size;
}

bool TcpConnectionImpl::flush() {
    while (queued_ != 0) {
        IoVec vecs[kMaxIov];
        int n = 0;
        std::size_t offered = 0;
        for (std::deque<std::string>::iterator it = output_.begin();
             it != output_.end() && n < static_cast<int>(kMaxIov); ++it) {
            const std::size_t skip = (it == output_.begin()) ? frontOffset_ : 0;
            setIoVec(vecs[n++], it->data() + skip, it->size() - skip);
            offered += it->size() - skip;
        }
        std::error_code ec;
        const long w = writev(fd_, vecs, n, ec);
        if (w < 0) {
            if (wouldBlock(ec)) {
                watcher_->rearm(IoEvents::Writable);
                return true;
            }
            closeWithError(ec);
            return false;
        }
        std::size_t done = static_cast<std::size_t>(w);
        bytesSent_ += done;
        PULSE_LOG(Trace, "tcp", "#%llu wrote %llu queued bytes", static_cast<unsigned long long>(id_),
                  static_cast<unsigned long long>(done));
        queued_ -= done;
        if (idleTimer_) touch();
        while (done > 0) {
            std::string& front = output_.front();
            const std::size_t left = front.size() - frontOffset_;
            if (done < left) {
                frontOffset_ += done;
                break;
            }
            done -= left;
            frontOffset_ = 0;
            if (spare_.size() < kMaxSpare && front.capacity() <= 4 * kCoalesceLimit) {
                front.clear();
                spare_.push_back(std::move(front));
            }
            output_.pop_front();
        }
        if (static_cast<std::size_t>(w) < offered) { // socket buffer full
            watcher_->rearm(IoEvents::Writable);
            return true;
        }
    }
    return true;
}

void TcpConnectionImpl::handleWrite() {
    if (queued_ == 0) return;
    TcpConnectionPtr guard = self();
    if (!flush()) return;
    if (queued_ != 0) return;

    if (writeCompleteCallback() && state_ == TcpState::Connected) writeCompleteCallback()(guard);
    if (shutdownRequested_ && queued_ == 0 && state_ != TcpState::Disconnected) shutdownWrite();
}

void TcpConnectionImpl::shutdownWrite() {
    if (writeShutdown_ || fd_ == kInvalidHandle) return;
    writeShutdown_ = true;
#if defined(PULSE_PLATFORM_WINDOWS)
    ::shutdown(static_cast<SOCKET>(fd_), SD_SEND);
#else
    ::shutdown(fd_, SHUT_WR);
#endif
    if (peerShutdown_) closeWithError(std::error_code());
}

// --- closing ---------------------------------------------------------------------

void TcpConnectionImpl::releaseSocket() {
    if (watcher_) watcher_->stop();
    if (idleTimer_) idleTimer_->cancel();
    closeSocket(fd_);
    fd_ = kInvalidHandle;
    output_.clear();
    queued_ = 0;
    frontOffset_ = 0;
}

void TcpConnectionImpl::closeWithError(std::error_code ec) {
    if (state_ == TcpState::Disconnected) return;
    if (state_ == TcpState::Connecting) {
        failConnect(ec);
        return;
    }
    TcpConnectionPtr guard = self();
    PULSE_LOG(Debug, "tcp", "#%llu %s closed%s%s (received %llu, sent %llu bytes)",
              static_cast<unsigned long long>(id_), peer_.toString().c_str(), ec ? ": " : "",
              ec ? ec.message().c_str() : "", static_cast<unsigned long long>(bytesReceived_),
              static_cast<unsigned long long>(bytesSent_));
    state_ = TcpState::Disconnected;
    releaseSocket();
    unlink();

    TcpCloseCallback& cb = closeCallback();
    if (cb) cb(guard, ec);
    if (owner_) owner_->connectionClosed(guard, ec);
}

void TcpConnectionImpl::closeSilently() {
    state_ = TcpState::Disconnected;
    releaseSocket();
}

void TcpConnectionImpl::onLoopDestroyed() {
    // Called by ~EventManager (CC-11): close with a callback, then forget
    // the loop: watchers and timers are detached right after. The owner may
    // drop its reference inside the callback: keep this object alive here.
    TcpConnectionPtr guard = self();
    linkedTo_ = nullptr; // the loop has already unlinked it
    if (state_ == TcpState::Connecting) {
        failConnect(make_error_code(error::loop_destroyed));
    } else {
        closeWithError(make_error_code(error::loop_destroyed));
    }
    releaseSocket();
    idleTimer_.reset();
    loop_.store(nullptr, std::memory_order_release);
}

// --- moving to another loop (TC-11) --------------------------------------------
//
// 1. moveTo(), on the current loop: marks the connection as moving, which
//    stops reading (and framed() between frames), and posts step 2.
// 2. finishMoveOut(), on the current loop once the callback that asked has
//    returned: unregisters the socket and timers here, updates the owner's
//    registry, posts step 3, then points loop_ at the new loop.
// 3. adopt(), on the new loop: registers the socket and timers there, runs
//    onMoved, then reads and writes whatever waited meanwhile.
// Tasks posted for the connection meanwhile follow it (RoutedTask) and are
// queued behind step 3. The socket never closes; data that arrives during
// the move waits in the kernel.

std::error_code TcpConnectionImpl::moveTo(EventManager& target, TcpConnectionCallback onMoved) {
    if (state_ != TcpState::Connected && state_ != TcpState::Disconnecting)
        return make_error_code(error::not_connected);
    if (moving_) return make_error_code(error::move_in_progress);
    if (owner_ != nullptr && !owner_->canMove()) return make_error_code(error::not_supported);
    EventManager* from = home();
    if (from == nullptr) return make_error_code(error::no_event_manager);
    moving_ = true;
    moveTarget_ = &target;
    moveDone_ = std::move(onMoved);
    std::shared_ptr<TcpConnectionImpl> me = std::static_pointer_cast<TcpConnectionImpl>(self());
    from->post([me] { me->finishMoveOut(); });
    return std::error_code();
}

void TcpConnectionImpl::finishMoveOut() {
    EventManager* target = moveTarget_;
    TcpConnectionCallback onMoved = std::move(moveDone_);
    moveTarget_ = nullptr;
    if (target == nullptr) return;
    if (state_ == TcpState::Disconnected || fd_ == kInvalidHandle) {
        moving_ = false; // closed before it could move: onClose has run, onMoved never will
        return;
    }
    EventManager* from = home();
    std::shared_ptr<TcpConnectionImpl> me = std::static_pointer_cast<TcpConnectionImpl>(self());
    watcher_->stop();
    watcher_.reset(); // a watcher belongs to its loop: the new loop makes its own
    idleTimer_.reset();
    unlink();
    if (owner_) owner_->connectionMoving(me, *target);
    PULSE_LOG(Debug, "tcp", "#%llu moving to another loop", static_cast<unsigned long long>(id_));

    // Queue adopt() first, then publish the new loop, so work routed to the
    // new loop from now on lands behind adopt(). adopt() sets loop_ itself
    // and may even move the connection on before this store: store only if
    // loop_ still names this loop.
    AdoptTask adoptTask = {me, std::move(onMoved)};
    target->post(std::move(adoptTask));
    loop_.compare_exchange_strong(from, target, std::memory_order_acq_rel);
}

void TcpConnectionImpl::adopt(TcpConnectionCallback onMoved) {
    EventManager* here = EventManager::current();
    loop_.store(here, std::memory_order_release);
    moving_ = false;
    TcpConnectionPtr guard = self();
    if (state_ == TcpState::Disconnected || fd_ == kInvalidHandle) return;

    linkTo(*here);
    watcher_.reset(new IoWatcher(*here));
    std::error_code ec = watcher_->start(fd_, IoEvents::Readable | IoEvents::Writable | IoEvents::EdgeTriggered,
                                         [this](unsigned events) { handleEvents(events); });
    if (ec) {
        closeWithError(ec);
        return;
    }
    if (options_.idleTimeout.count() > 0) {
        // The idle clock keeps running across the move.
        const Nanos timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(options_.idleTimeout).count();
        const Nanos idle = nowNs() - lastActivity_;
        armIdleTimer(idle < timeout ? timeout - idle : 0);
    }
    PULSE_LOG(Debug, "tcp", "#%llu moved", static_cast<unsigned long long>(id_));

    if (onMoved) onMoved(guard);
    if (state_ == TcpState::Disconnected || moving_) return;
    // Bytes left in the input buffer (frames after the one that asked for the
    // move, say), then anything that arrived during the move.
    if (!input_.empty()) redeliver_ = true;
    redeliverBuffered();
    if (state_ == TcpState::Disconnected || moving_) return;
    handleRead(true);
    if (state_ != TcpState::Disconnected && !moving_ && queued_ != 0) handleWrite();
}

// --- idle timeout (TC-08) ------------------------------------------------------

void TcpConnectionImpl::touch() { lastActivity_ = nowNs(); }

void TcpConnectionImpl::armIdleTimer(Nanos delay) {
    EventManager* where = home();
    if (where == nullptr) return;
    if (!idleTimer_) idleTimer_.reset(new Timer(*where));
    idleTimer_->startAfter(std::chrono::nanoseconds(delay), [this] {
        if (state_ == TcpState::Disconnected) return;
        TcpConnectionPtr guard = self();
        const Nanos timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(options_.idleTimeout).count();
        if (timeout <= 0) return;
        const Nanos idle = nowNs() - lastActivity_;
        if (idle >= timeout) {
            PULSE_LOG(Debug, "tcp", "#%llu idle for %lld ms", static_cast<unsigned long long>(id_),
                      static_cast<long long>(idle / 1000000));
            closeWithError(make_error_code(error::idle_timeout));
        } else {
            armIdleTimer(timeout - idle);
        }
    });
}

std::error_code applyKeepAlive(NativeHandle fd, const TcpKeepAlive& ka) {
    std::error_code ec = setOption(fd, SOL_SOCKET, SO_KEEPALIVE, ka.enabled ? 1 : 0);
    if (ec || !ka.enabled) return ec;
#if defined(PULSE_PLATFORM_WINDOWS)
    if (ka.idle.count() > 0 || ka.interval.count() > 0) {
        tcp_keepalive vals;
        vals.onoff = 1;
        vals.keepalivetime = static_cast<ULONG>(ka.idle.count() > 0 ? ka.idle.count() * 1000 : 7200000);
        vals.keepaliveinterval = static_cast<ULONG>(ka.interval.count() > 0 ? ka.interval.count() * 1000 : 1000);
        DWORD bytes = 0;
        if (::WSAIoctl(static_cast<SOCKET>(fd), SIO_KEEPALIVE_VALS, &vals, sizeof vals, nullptr, 0, &bytes, nullptr,
                       nullptr) != 0)
            return lastSocketError();
    }
    if (ka.count > 0) {
#  if defined(TCP_KEEPCNT)
        ec = setOption(fd, IPPROTO_TCP, TCP_KEEPCNT, ka.count);
#  else
        ec = make_error_code(error::not_supported);
#  endif
    }
    return ec;
#else
    if (ka.idle.count() > 0) {
#  if defined(TCP_KEEPIDLE)
        ec = setOption(fd, IPPROTO_TCP, TCP_KEEPIDLE, static_cast<int>(ka.idle.count()));
#  elif defined(TCP_KEEPALIVE) // macOS
        ec = setOption(fd, IPPROTO_TCP, TCP_KEEPALIVE, static_cast<int>(ka.idle.count()));
#  else
        ec = make_error_code(error::not_supported);
#  endif
        if (ec) return ec;
    }
    if (ka.interval.count() > 0) {
#  if defined(TCP_KEEPINTVL)
        ec = setOption(fd, IPPROTO_TCP, TCP_KEEPINTVL, static_cast<int>(ka.interval.count()));
#  else
        ec = make_error_code(error::not_supported);
#  endif
        if (ec) return ec;
    }
    if (ka.count > 0) {
#  if defined(TCP_KEEPCNT)
        ec = setOption(fd, IPPROTO_TCP, TCP_KEEPCNT, ka.count);
#  else
        ec = make_error_code(error::not_supported);
#  endif
    }
    return ec;
#endif
}

} // namespace detail

// ---------------------------------------------------------------------------
// Public TcpConnection methods
// ---------------------------------------------------------------------------

using detail::impl;

std::uint64_t TcpConnection::id() const noexcept { return impl(*this).id_; }
TcpState TcpConnection::state() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).state_;
}
bool TcpConnection::connected() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).state_ == TcpState::Connected;
}
const Endpoint& TcpConnection::localEndpoint() const noexcept { return impl(*this).local_; }
const Endpoint& TcpConnection::peerEndpoint() const noexcept { return impl(*this).peer_; }
NativeHandle TcpConnection::nativeHandle() const noexcept { return impl(*this).fd_; }
EventManager* TcpConnection::loop() const noexcept { return impl(*this).home(); }

std::error_code TcpConnection::send(ByteView data) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).sendParts(&data, 1, nullptr);
}

std::error_code TcpConnection::send(std::string&& data) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    const ByteView view(data);
    return impl(*this).sendParts(&view, 1, &data);
}

std::error_code TcpConnection::send(const ByteView* parts, std::size_t count) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).sendParts(parts, count, nullptr);
}

std::error_code TcpConnection::send(Buffer& data) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    const ByteView view = data.view();
    std::error_code ec = impl(*this).sendParts(&view, 1, nullptr);
    if (!ec) data.retrieveAll();
    return ec;
}

void TcpConnection::sendFromAnyThread(std::string data) {
    TcpConnectionPtr me = shared_from_this();
    // Routed: if the connection moves meanwhile, the send follows it.
    impl(*this).post([me, data]() mutable { (void)me->send(std::move(data)); }); // errors reach onClose
}

std::size_t TcpConnection::bytesQueued() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).queued_;
}

void TcpConnection::shutdown() {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (c.state_ != TcpState::Connected && c.state_ != TcpState::Disconnecting) return;
    c.shutdownRequested_ = true;
    c.state_ = TcpState::Disconnecting;
    if (c.queued_ == 0) c.shutdownWrite();
}

void TcpConnection::close() {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (c.state_ == TcpState::Connecting) {
        c.failConnect(std::make_error_code(std::errc::operation_canceled));
    } else {
        c.closeWithError(std::error_code());
    }
}

void TcpConnection::abort() {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (c.fd_ != kInvalidHandle) {
        linger lg;
        lg.l_onoff = 1;
        lg.l_linger = 0;
        (void)detail::setOptionRaw(c.fd_, SOL_SOCKET, SO_LINGER, &lg, sizeof lg); // best effort
    }
    close();
}

void TcpConnection::pauseRead() {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).readPaused_ = true;
}

void TcpConnection::resumeRead() {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (!c.readPaused_) return;
    c.readPaused_ = false;
    if (!c.input_.empty()) c.redeliver_ = true;
    // Data may have arrived while paused without a new edge: look now.
    c.scheduleRead();
}

bool TcpConnection::readPaused() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).readPaused_;
}

std::error_code TcpConnection::setNoDelay(bool on) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (c.fd_ == kInvalidHandle) return make_error_code(error::not_connected);
    c.options_.noDelay = on;
    return detail::setOption(c.fd_, IPPROTO_TCP, TCP_NODELAY, on ? 1 : 0);
}

std::error_code TcpConnection::setKeepAlive(const TcpKeepAlive& keepAlive) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (c.fd_ == kInvalidHandle) return make_error_code(error::not_connected);
    c.options_.keepAlive = keepAlive;
    return detail::applyKeepAlive(c.fd_, keepAlive);
}

std::error_code TcpConnection::setSendBufferSize(int bytes) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (c.fd_ == kInvalidHandle) return make_error_code(error::not_connected);
    return detail::setOption(c.fd_, SOL_SOCKET, SO_SNDBUF, bytes);
}

std::error_code TcpConnection::setReceiveBufferSize(int bytes) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    if (c.fd_ == kInvalidHandle) return make_error_code(error::not_connected);
    return detail::setOption(c.fd_, SOL_SOCKET, SO_RCVBUF, bytes);
}

void TcpConnection::setHighWatermark(std::size_t bytes) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).options_.highWatermark = bytes;
}

void TcpConnection::setIdleTimeout(std::chrono::milliseconds timeout) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    detail::TcpConnectionImpl& c = impl(*this);
    c.options_.idleTimeout = timeout;
    if (timeout.count() <= 0) {
        if (c.idleTimer_) c.idleTimer_->cancel();
        return;
    }
    if (c.state_ == TcpState::Connected || c.state_ == TcpState::Disconnecting) {
        c.touch();
        c.armIdleTimer(std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count());
    }
}

void TcpConnection::onData(TcpDataCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).own_.onData = std::move(cb);
}
void TcpConnection::onWriteComplete(TcpConnectionCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).own_.onWriteComplete = std::move(cb);
}
void TcpConnection::onHighWatermark(TcpHighWatermarkCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).own_.onHighWatermark = std::move(cb);
}
void TcpConnection::onPeerShutdown(TcpConnectionCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).own_.onPeerShutdown = std::move(cb);
}
void TcpConnection::onClose(TcpCloseCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).own_.onClose = std::move(cb);
}

void TcpConnection::setContext(std::shared_ptr<void> value) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    impl(*this).context_ = std::move(value);
}
const std::shared_ptr<void>& TcpConnection::context() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).context_;
}

std::error_code TcpConnection::moveTo(EventManager& target, TcpConnectionCallback onMoved) {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).moveTo(target, std::move(onMoved));
}

bool TcpConnection::moving() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl(*this).home());
    return impl(*this).moving_;
}

std::uint64_t TcpConnection::bytesReceived() const noexcept { return impl(*this).bytesReceived_; }
std::uint64_t TcpConnection::bytesSent() const noexcept { return impl(*this).bytesSent_; }

} // namespace pulse
