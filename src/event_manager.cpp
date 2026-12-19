#include "detail/loop_impl.h"
#include "detail/log.h"

#include "pulsenet/error.h"

#include <cstdio>
#include <cstdlib>
#include <utility>

namespace pulse {

namespace detail {

void fail(std::error_code ec, const char* what) {
    PULSE_LOG(Error, "loop", "%s: %s", what, ec.message().c_str());
#if PULSE_HAS_EXCEPTIONS
    throw std::system_error(ec, what);
#else
    // About to abort: say why even without a sink.
    if (!haveLogSink()) std::fprintf(stderr, "pulse: %s: %s\n", what, ec.message().c_str());
    std::abort();
#endif
}

} // namespace detail

namespace {
thread_local EventManager* tlsCurrent = nullptr;
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

EventManager::Impl::Impl(EventManager* owner_, const EventManagerOptions& options_)
    : owner(owner_), options(options_), threadId(std::this_thread::get_id()),
      events(static_cast<std::size_t>(options_.maxEventsPerWait > 0 ? options_.maxEventsPerWait : 1)),
      dispatchEvents(nullptr), dispatchCount(0), dispatchIndex(0), currentWatcher(nullptr),
      currentWatcherDestroyed(false), running(false), inIteration(false), watchers(nullptr), activeWatchers(0),
      ownedTimers(nullptr), resources(nullptr), pendingTasks(0), wakePending(false), stopRequested(false), pad() {}

bool EventManager::Impl::runIteration(detail::Nanos limit) {
    assert(!inIteration && "EventManager: run() or runOnce() called from inside a callback");
    inIteration = true;

    detail::Nanos deadline;
    if (options.busyPoll || pendingTasks.load(std::memory_order_acquire) != 0) {
        deadline = 0; // already passed: poll without blocking
    } else {
        deadline = timers.nextDeadline();
        if (limit < deadline) deadline = limit;
    }

    std::error_code ec;
    int count = poller->wait(events.data(), static_cast<int>(events.size()), deadline, ec);
    if (ec) {
        inIteration = false;
        detail::fail(ec, "pulse: event backend wait failed");
    }

    bool ran = false;
    if (count > 0) {
        dispatchIo(count);
        ran = true;
    }
    if (timers.armedCount() != 0 && expireTimers(detail::nowNs())) ran = true;
    if (runTasks()) ran = true;

    inIteration = false;
    return ran;
}

void EventManager::Impl::dispatchIo(int count) {
    dispatchEvents = events.data();
    dispatchCount = count;
    for (dispatchIndex = 0; dispatchIndex < count; ++dispatchIndex) {
        detail::PollEvent& ev = events[static_cast<std::size_t>(dispatchIndex)];
        IoWatcher* w = static_cast<IoWatcher*>(ev.context);
        if (w == nullptr || !w->callback_) continue; // stopped earlier in this batch

        currentWatcher = w;
        currentWatcherDestroyed = false;
        const unsigned fired = ev.events;
        guarded([w, fired] { w->callback_(fired); });
        // The callback may have destroyed the watcher: touch it only if not.
        if (!currentWatcherDestroyed && w->hasPendingCallback_) {
            w->callback_ = std::move(w->pendingCallback_);
            w->hasPendingCallback_ = false;
        }
        currentWatcher = nullptr;
    }
    dispatchEvents = nullptr;
    dispatchCount = 0;
    dispatchIndex = 0;
}

bool EventManager::Impl::expireTimers(detail::Nanos now) {
    expired.clear();
    timers.popExpired(now, expired);
    bool fired = false;

    for (std::size_t i = 0; i < expired.size(); ++i) {
        const detail::TimerQueue::Expired e = expired[i];
        // Cancelled or re-armed by an earlier callback in this batch.
        if (!timers.stillDue(e)) continue;

        detail::TimerQueue::Node& n = timers.node(e.index); // stable: nodes live in a deque
        fired = true;

        if (n.periodic) {
            // Re-arm first, so cancel() or reschedule() inside the callback wins.
            const detail::Nanos next =
                n.fixedRate ? detail::addClamped(n.deadline, n.interval) : detail::addClamped(now, n.interval);
            timers.arm(e.index, next);
            n.firing = true;
            if (n.callback) guarded([&n] { n.callback(); });
            timers.finishFiring(e.index);
        } else if (n.owned) {
            n.firing = true;
            if (n.callback) guarded([&n] { n.callback(); });
            timers.finishFiring(e.index);
        } else {
            // Detached one-shot: free the slot first; it is never reused while
            // its callback runs because the callback has been moved out.
            Task callback = std::move(n.callback);
            timers.release(e.index);
            if (callback) guarded([&callback] { callback(); });
        }
    }
    expired.clear();
    return fired;
}

bool EventManager::Impl::runTasks() {
    // Lower the flag before taking the count: a producer that finds it
    // lowered will write the wake-up, so no task is left waiting unseen.
    wakePending.store(false, std::memory_order_seq_cst);
    const std::size_t announced = pendingTasks.exchange(0, std::memory_order_seq_cst);
    if (announced == 0) return false;

    // Run only the tasks announced so far; tasks they post run next iteration.
    std::size_t done = 0;
    Task task;
    while (done < announced && tasks.pop(task)) {
        ++done;
        guarded([&task] { task(); });
        task = nullptr;
    }
    // A push still in progress hid the rest; its producer will wake the loop.
    if (done < announced) pendingTasks.fetch_add(announced - done, std::memory_order_relaxed);
    return done > 0;
}

bool EventManager::Impl::hasWork() const {
    return activeWatchers != 0 || timers.armedCount() != 0 || pendingTasks.load(std::memory_order_acquire) != 0;
}

void EventManager::Impl::handleException(const std::exception_ptr& ep) {
#if PULSE_HAS_EXCEPTIONS && !defined(PULSE_NO_LOGGING)
    // CC-08: log it, then pass it on.
    if (logEnabled(LogLevel::Error)) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            detail::logText(LogLevel::Error, "loop", "exception escaped a callback: %s%s", e.what(),
                            exceptionHandler ? "" : " (no handler set: terminating)");
        } catch (...) {
            detail::logText(LogLevel::Error, "loop", "non-standard exception escaped a callback%s",
                            exceptionHandler ? "" : " (no handler set: terminating)");
        }
    }
#endif
    if (!exceptionHandler) std::terminate();
#if PULSE_HAS_EXCEPTIONS
    try {
        exceptionHandler(ep);
    } catch (...) {
        std::terminate();
    }
#else
    exceptionHandler(ep);
#endif
}

void EventManager::Impl::linkWatcher(IoWatcher* w) {
    w->prev_ = nullptr;
    w->next_ = watchers;
    if (watchers) watchers->prev_ = w;
    watchers = w;
}

void EventManager::Impl::unlinkWatcher(IoWatcher* w) {
    if (w->prev_) w->prev_->next_ = w->next_;
    else watchers = w->next_;
    if (w->next_) w->next_->prev_ = w->prev_;
    w->prev_ = w->next_ = nullptr;
}

void EventManager::Impl::forgetPendingEvents(void* context) {
    for (int i = dispatchIndex + 1; i < dispatchCount; ++i) {
        if (dispatchEvents[i].context == context) dispatchEvents[i].context = nullptr;
    }
}

void EventManager::Impl::linkResource(detail::LoopResource* r) {
    r->prevResource_ = nullptr;
    r->nextResource_ = resources;
    if (resources) resources->prevResource_ = r;
    resources = r;
    r->linked_ = true;
}

void EventManager::Impl::unlinkResource(detail::LoopResource* r) {
    if (!r->linked_) return;
    if (r->prevResource_) r->prevResource_->nextResource_ = r->nextResource_;
    else resources = r->nextResource_;
    if (r->nextResource_) r->nextResource_->prevResource_ = r->prevResource_;
    r->prevResource_ = r->nextResource_ = nullptr;
    r->linked_ = false;
}

// Close every socket-owning object (CC-11). Each call may unlink or destroy
// any resource, so always restart from the head.
void EventManager::Impl::closeResources() {
    while (resources != nullptr) {
        detail::LoopResource* r = resources;
        unlinkResource(r);
        guarded([r] { r->onLoopDestroyed(); });
    }
}

// Detach every handle still bound to this loop (CC-11).
void EventManager::Impl::detachAll() {
    for (IoWatcher* w = watchers; w != nullptr;) {
        IoWatcher* next = w->next_;
        if (w->active_) (void)poller->remove(w->handle_);
        w->active_ = false;
        w->loop_ = nullptr;
        w->prev_ = w->next_ = nullptr;
        w = next;
    }
    watchers = nullptr;
    activeWatchers = 0;
    for (Timer* t = ownedTimers; t != nullptr;) {
        Timer* next = t->next_;
        t->loop_ = nullptr;
        t->prev_ = t->next_ = nullptr;
        t = next;
    }
    ownedTimers = nullptr;
}

void EventManager::Impl::linkTimer(Timer* t) {
    t->prev_ = nullptr;
    t->next_ = ownedTimers;
    if (ownedTimers) ownedTimers->prev_ = t;
    ownedTimers = t;
}

void EventManager::Impl::unlinkTimer(Timer* t) {
    if (t->prev_) t->prev_->next_ = t->next_;
    else ownedTimers = t->next_;
    if (t->next_) t->next_->prev_ = t->prev_;
    t->prev_ = t->next_ = nullptr;
}

std::uint32_t EventManager::Impl::createTimer(detail::Nanos interval, Task callback, bool periodic, bool fixedRate) {
    const std::uint32_t index = timers.allocate(false);
    detail::TimerQueue::Node& n = timers.node(index);
    n.callback = std::move(callback);
    n.interval = interval;
    n.periodic = periodic;
    n.fixedRate = fixedRate;
    timers.arm(index, detail::addClamped(detail::nowNs(), interval));
    return index;
}

bool EventManager::Impl::timerActive(std::uint32_t index, std::uint32_t generation) const {
    return timers.valid(index, generation) && timers.armed(index);
}

bool EventManager::Impl::timerCancel(std::uint32_t index, std::uint32_t generation) {
    if (!timers.valid(index, generation)) return false;
    const bool wasArmed = timers.armed(index);
    timers.release(index); // deferred while its callback runs
    return wasArmed;
}

bool EventManager::Impl::timerRestart(std::uint32_t index, std::uint32_t generation, bool newInterval,
                                      detail::Nanos interval) {
    if (!timers.valid(index, generation)) return false;
    detail::TimerQueue::Node& n = timers.node(index);
    if (n.releasePending) return false;
    if (newInterval) n.interval = interval;
    timers.arm(index, detail::addClamped(detail::nowNs(), n.interval));
    return true;
}

// ---------------------------------------------------------------------------
// EventManager
// ---------------------------------------------------------------------------

EventManager::EventManager(const EventManagerOptions& options) : impl_(nullptr) {
    if (tlsCurrent != nullptr) detail::fail(make_error_code(error::loop_already_exists), "pulse::EventManager");

    std::error_code ec;
    std::unique_ptr<detail::Poller> poller = detail::createPoller(ec);
    if (!poller) detail::fail(ec, "pulse::EventManager: cannot create the event backend");

    impl_ = new Impl(this, options);
    impl_->poller = std::move(poller);
    tlsCurrent = this;
}

EventManager::~EventManager() {
    Impl* im = impl_;
    PULSE_ASSERT_LOOP_THREAD(*im);

    im->closeResources();
    im->detachAll();
    if (tlsCurrent == this) tlsCurrent = nullptr;
    delete im;
}

EventManager* EventManager::current() noexcept { return tlsCurrent; }

void EventManager::run() {
    Impl& im = *impl_;
    PULSE_ASSERT_LOOP_THREAD(im);
    assert(!im.running && "EventManager::run() is not re-entrant");

    struct RunningScope {
        explicit RunningScope(Impl& i) : impl(i) { impl.running = true; }
        ~RunningScope() {
            impl.running = false;
            impl.stopRequested.store(false, std::memory_order_release);
        }
        Impl& impl;
    } scope(im);

    while (!im.stopRequested.load(std::memory_order_acquire)) {
        if (im.options.exitWhenIdle && !im.hasWork()) break;
        im.runIteration(detail::kNoDeadline);
    }
}

bool EventManager::runOnce(std::chrono::nanoseconds timeout) {
    PULSE_ASSERT_LOOP_THREAD(*impl_);
    return impl_->runIteration(detail::addClamped(detail::nowNs(), timeout.count()));
}

void EventManager::stop() noexcept {
    impl_->stopRequested.store(true, std::memory_order_release);
    if (!isInLoopThread()) impl_->poller->wakeup();
}

void EventManager::post(Task task) {
    if (!task) return;
    Impl& im = *impl_;
    if (std::this_thread::get_id() == im.threadId) {
        // The loop thread checks pendingTasks before it blocks: no wake-up needed.
        im.tasks.pushLocal(std::move(task));
        im.pendingTasks.fetch_add(1, std::memory_order_seq_cst);
        return;
    }
    im.tasks.push(std::move(task));
    im.pendingTasks.fetch_add(1, std::memory_order_seq_cst);
    if (!im.wakePending.exchange(true, std::memory_order_seq_cst)) im.poller->wakeup();
}

void EventManager::dispatch(Task task) {
    if (!task) return;
    if (isInLoopThread()) {
        impl_->guarded([&task] { task(); });
    } else {
        post(std::move(task));
    }
}

bool EventManager::isInLoopThread() const noexcept { return std::this_thread::get_id() == impl_->threadId; }

TimerHandle EventManager::runAfter(std::chrono::nanoseconds delay, Task callback) {
    PULSE_ASSERT_LOOP_THREAD(*impl_);
    if (!callback) return TimerHandle();
    const std::uint32_t index = impl_->createTimer(delay.count(), std::move(callback), false, false);
    return TimerHandle(this, index, impl_->timers.node(index).generation);
}

TimerHandle EventManager::runEvery(std::chrono::nanoseconds interval, Task callback, TimerMode mode) {
    PULSE_ASSERT_LOOP_THREAD(*impl_);
    if (!callback) return TimerHandle();
    const std::uint32_t index =
        impl_->createTimer(interval.count(), std::move(callback), true, mode == TimerMode::FixedRate);
    return TimerHandle(this, index, impl_->timers.node(index).generation);
}

void EventManager::setUnhandledExceptionHandler(Function<void(std::exception_ptr)> handler) {
    PULSE_ASSERT_LOOP_THREAD(*impl_);
    impl_->exceptionHandler = std::move(handler);
}

std::size_t EventManager::activeHandles() const noexcept {
    return impl_->activeWatchers + impl_->timers.armedCount() + impl_->pendingTasks.load(std::memory_order_acquire);
}

const char* EventManager::backendName() const noexcept { return impl_->poller->name(); }

// ---------------------------------------------------------------------------
// TimerHandle
// ---------------------------------------------------------------------------

bool TimerHandle::active() const noexcept { return loop_ != nullptr && loop_->impl_->timerActive(index_, generation_); }

bool TimerHandle::cancel() noexcept { return loop_ != nullptr && loop_->impl_->timerCancel(index_, generation_); }

bool TimerHandle::restart() noexcept {
    return loop_ != nullptr && loop_->impl_->timerRestart(index_, generation_, false, 0);
}

bool TimerHandle::reschedule(std::chrono::nanoseconds interval) noexcept {
    return loop_ != nullptr && loop_->impl_->timerRestart(index_, generation_, true, interval.count());
}

} // namespace pulse
