#include "detail/loop_impl.h"

#include <utility>

namespace pulse {

Timer::Timer(EventManager& loop) : loop_(&loop), index_(0), started_(false), prev_(nullptr), next_(nullptr) {
    EventManager::Impl& im = *loop.impl_;
    PULSE_ASSERT_LOOP_THREAD(im);
    index_ = im.timers.allocate(true);
    im.linkTimer(this);
}

Timer::~Timer() {
    if (loop_ == nullptr) return;
    EventManager::Impl& im = *loop_->impl_;
    im.unlinkTimer(this);
    im.timers.release(index_); // deferred if destroyed inside its own callback
}

void Timer::startAfter(std::chrono::nanoseconds delay, Task callback) {
    if (loop_ == nullptr) return;
    EventManager::Impl& im = *loop_->impl_;
    im.timers.setCallback(index_, std::move(callback));
    detail::TimerQueue::Node& n = im.timers.node(index_);
    n.periodic = false;
    n.fixedRate = false;
    n.interval = delay.count();
    im.timers.arm(index_, detail::addClamped(detail::nowNs(), n.interval));
    started_ = true;
}

void Timer::startEvery(std::chrono::nanoseconds interval, Task callback, TimerMode mode) {
    if (loop_ == nullptr) return;
    EventManager::Impl& im = *loop_->impl_;
    im.timers.setCallback(index_, std::move(callback));
    detail::TimerQueue::Node& n = im.timers.node(index_);
    n.periodic = true;
    n.fixedRate = mode == TimerMode::FixedRate;
    n.interval = interval.count();
    im.timers.arm(index_, detail::addClamped(detail::nowNs(), n.interval));
    started_ = true;
}

bool Timer::cancel() noexcept {
    if (loop_ == nullptr) return false;
    EventManager::Impl& im = *loop_->impl_;
    const bool wasArmed = im.timers.armed(index_);
    im.timers.disarm(index_);
    return wasArmed;
}

bool Timer::restart() noexcept {
    if (loop_ == nullptr || !started_) return false;
    EventManager::Impl& im = *loop_->impl_;
    im.timers.arm(index_, detail::addClamped(detail::nowNs(), im.timers.node(index_).interval));
    return true;
}

bool Timer::reschedule(std::chrono::nanoseconds interval) noexcept {
    if (loop_ == nullptr || !started_) return false;
    EventManager::Impl& im = *loop_->impl_;
    im.timers.node(index_).interval = interval.count();
    im.timers.arm(index_, detail::addClamped(detail::nowNs(), interval.count()));
    return true;
}

bool Timer::active() const noexcept { return loop_ != nullptr && loop_->impl_->timers.armed(index_); }

} // namespace pulse
