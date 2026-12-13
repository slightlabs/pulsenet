#include "pulsenet/event_loop_thread.h"

#include "detail/log.h"

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace pulse {

// ---------------------------------------------------------------------------
// EventLoopThread
// ---------------------------------------------------------------------------

struct EventLoopThread::Impl {
    explicit Impl(const EventManagerOptions& o) : options(o), loop(nullptr), ready(false) {}

    EventManagerOptions options;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    EventManager* loop; // guarded by mutex; set while the thread's loop exists
    bool ready;

    void body(InitCallback init) {
        {
            EventManager em(options);
            if (init) init(em);
            {
                std::lock_guard<std::mutex> lock(mutex);
                loop = &em;
                ready = true;
            }
            cv.notify_all();
            PULSE_LOG(Debug, "pool", "loop thread started (%s backend)", em.backendName());
            // stop() before run() starts is not lost: run() checks the flag first.
            em.run();
            PULSE_LOG(Debug, "pool", "loop thread stopping");
            std::lock_guard<std::mutex> lock(mutex);
            loop = nullptr;
            // `em` is destroyed next, on this thread, closing what is left (CC-11).
        }
    }
};

EventLoopThread::EventLoopThread(const EventManagerOptions& options) : impl_(new Impl(options)) {}

EventLoopThread::~EventLoopThread() {
    stop();
    delete impl_;
}

EventManager& EventLoopThread::start(InitCallback init) {
    Impl& im = *impl_;
    std::unique_lock<std::mutex> lock(im.mutex);
    if (im.thread.joinable()) {
        assert(im.loop != nullptr && "EventLoopThread::start() after its loop stopped by itself");
        return *im.loop;
    }
    im.ready = false;
    // C++11 lambdas cannot move-capture: hand the callback over by pointer.
    std::shared_ptr<InitCallback> cb = std::make_shared<InitCallback>(std::move(init));
    im.thread = std::thread([&im, cb] { im.body(std::move(*cb)); });
    im.cv.wait(lock, [&im] { return im.ready; });
    return *im.loop;
}

void EventLoopThread::stop() {
    Impl& im = *impl_;
    if (!im.thread.joinable()) return;
    assert(im.thread.get_id() != std::this_thread::get_id() && "EventLoopThread::stop() from its own thread");
    {
        std::lock_guard<std::mutex> lock(im.mutex);
        if (im.loop) im.loop->stop();
    }
    im.thread.join();
    im.ready = false;
}

EventManager* EventLoopThread::loop() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->loop;
}

// ---------------------------------------------------------------------------
// EventLoopThreadPool
// ---------------------------------------------------------------------------

struct EventLoopThreadPool::Impl {
    Impl(EventManager& b, std::size_t n, const EventManagerOptions& o)
        : base(&b), count(n), options(o), next(0), started(false) {}

    EventManager* base;
    std::size_t count;
    EventManagerOptions options;
    std::vector<std::unique_ptr<EventLoopThread>> threads;
    std::vector<EventManager*> loops;
    std::atomic<std::size_t> next;
    std::atomic<bool> started;
};

EventLoopThreadPool::EventLoopThreadPool(EventManager& baseLoop, std::size_t threads,
                                         const EventManagerOptions& options)
    : impl_(new Impl(baseLoop, threads, options)) {}

EventLoopThreadPool::~EventLoopThreadPool() {
    stop();
    delete impl_;
}

void EventLoopThreadPool::start(InitCallback init) {
    Impl& im = *impl_;
    if (im.started.load(std::memory_order_acquire)) return;
    im.threads.reserve(im.count);
    im.loops.reserve(im.count);
    for (std::size_t i = 0; i < im.count; ++i) {
        im.threads.push_back(std::unique_ptr<EventLoopThread>(new EventLoopThread(im.options)));
        // Each thread gets its own copy of the callback.
        InitCallback each;
        if (init) {
            InitCallback* shared = &init;
            each = [shared](EventManager& loop) { (*shared)(loop); };
        }
        im.loops.push_back(&im.threads.back()->start(std::move(each)));
    }
    im.started.store(true, std::memory_order_release);
}

void EventLoopThreadPool::stop() {
    Impl& im = *impl_;
    if (!im.started.load(std::memory_order_acquire)) return;
    im.started.store(false, std::memory_order_release);
    // EventLoopThread::stop() signals the loop while holding the lock that
    // keeps it alive: signalling it here and joining later would race with
    // the thread destroying its loop as soon as it sees the stop flag.
    for (std::size_t i = 0; i < im.threads.size(); ++i) im.threads[i]->stop();
    im.threads.clear();
    im.loops.clear();
}

EventManager& EventLoopThreadPool::next() noexcept {
    Impl& im = *impl_;
    if (!im.started.load(std::memory_order_acquire) || im.loops.empty()) return *im.base;
    const std::size_t i = im.next.fetch_add(1, std::memory_order_relaxed);
    return *im.loops[i % im.loops.size()];
}

EventManager& EventLoopThreadPool::at(std::size_t index) const {
    assert(index < impl_->loops.size());
    return *impl_->loops[index];
}

std::vector<EventManager*> EventLoopThreadPool::loops() const { return impl_->loops; }
std::size_t EventLoopThreadPool::size() const noexcept { return impl_->count; }
bool EventLoopThreadPool::started() const noexcept { return impl_->started.load(std::memory_order_acquire); }
EventManager& EventLoopThreadPool::base() const noexcept { return *impl_->base; }

} // namespace pulse
