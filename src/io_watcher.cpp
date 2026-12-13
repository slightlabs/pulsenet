#include "detail/loop_impl.h"

#include "pulsenet/error.h"

#include <utility>

namespace pulse {

namespace {
const unsigned kInterestMask = IoEvents::Readable | IoEvents::Writable | IoEvents::EdgeTriggered;
static_assert(static_cast<unsigned>(IoEvents::EdgeTriggered) == static_cast<unsigned>(detail::kPollEdgeTriggered),
              "IoEvents and PollFlags must agree");
} // namespace

IoWatcher::IoWatcher(EventManager& loop)
    : loop_(&loop), handle_(kInvalidHandle), events_(0), active_(false), hasPendingCallback_(false), prev_(nullptr),
      next_(nullptr) {
    EventManager::Impl& im = *loop.impl_;
    PULSE_ASSERT_LOOP_THREAD(im);
    im.linkWatcher(this);
}

IoWatcher::~IoWatcher() {
    if (loop_ == nullptr) return;
    EventManager::Impl& im = *loop_->impl_;
    stop();
    if (im.currentWatcher == this) im.currentWatcherDestroyed = true;
    im.unlinkWatcher(this);
}

std::error_code IoWatcher::start(NativeHandle fd, unsigned interest, Callback callback) {
    if (loop_ == nullptr) return make_error_code(error::no_event_manager);
    if (active_) return make_error_code(error::already_started);
    if (fd == kInvalidHandle) return std::make_error_code(std::errc::bad_file_descriptor);

    EventManager::Impl& im = *loop_->impl_;
    PULSE_ASSERT_LOOP_THREAD(im);
    std::error_code ec = im.poller->add(fd, interest & kInterestMask, this);
    if (ec) return ec;

    if (im.currentWatcher == this) {
        // Restarted from inside its own callback: swap once that returns.
        pendingCallback_ = std::move(callback);
        hasPendingCallback_ = true;
    } else {
        callback_ = std::move(callback);
    }
    handle_ = fd;
    events_ = interest & kInterestMask;
    active_ = true;
    ++im.activeWatchers;
    return std::error_code();
}

std::error_code IoWatcher::modify(unsigned interest) {
    if (loop_ == nullptr) return make_error_code(error::no_event_manager);
    if (!active_) return std::make_error_code(std::errc::invalid_argument);
    std::error_code ec = loop_->impl_->poller->modify(handle_, interest & kInterestMask, this);
    if (!ec) events_ = interest & kInterestMask;
    return ec;
}

void IoWatcher::rearm(unsigned directions) noexcept {
    if (!active_ || loop_ == nullptr) return;
    loop_->impl_->poller->rearm(handle_, directions & (IoEvents::Readable | IoEvents::Writable));
}

void IoWatcher::stop() noexcept {
    if (!active_ || loop_ == nullptr) return;
    EventManager::Impl& im = *loop_->impl_;
    (void)im.poller->remove(handle_); // a handle already closed is not an error
    im.forgetPendingEvents(this);
    --im.activeWatchers;
    active_ = false;
    handle_ = kInvalidHandle;
    events_ = 0;
    // callback_ is kept: it may be the callable that is running right now.
}

} // namespace pulse
