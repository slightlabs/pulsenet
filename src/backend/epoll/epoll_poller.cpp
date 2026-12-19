// Linux backend: epoll + eventfd wake-up + timerfd (EM-07, EM-12, PF-02, PF-06).
//
// - Socket handles can ask for edge-triggered mode (kPollEdgeTriggered);
//   raw watchers are level-triggered.
// - One timerfd per loop, armed with an absolute CLOCK_MONOTONIC deadline and
//   re-armed only when the earliest deadline moves earlier. epoll_wait() then
//   blocks without a timeout, so timer precision is not limited to the
//   millisecond resolution of the epoll_wait() timeout argument.
#include "detail/poller.h"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <vector>

namespace pulse {
namespace detail {

namespace {

std::error_code lastError() { return std::error_code(errno, std::system_category()); }

std::uint32_t toEpoll(unsigned interest) {
    std::uint32_t ev = 0;
    if (interest & kPollReadable) ev |= EPOLLIN | EPOLLRDHUP;
    if (interest & kPollWritable) ev |= EPOLLOUT;
    if (interest & kPollEdgeTriggered) ev |= EPOLLET;
    return ev;
}

unsigned fromEpoll(std::uint32_t ev) {
    unsigned flags = 0;
    if (ev & (EPOLLIN | EPOLLPRI)) flags |= kPollReadable;
    if (ev & EPOLLOUT) flags |= kPollWritable;
    if (ev & EPOLLERR) flags |= kPollError;
    if (ev & (EPOLLHUP | EPOLLRDHUP)) flags |= kPollHangup;
    return flags;
}

void closeFd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

// Read and discard an eventfd / timerfd counter.
void drain(int fd) {
    std::uint64_t value;
    if (::read(fd, &value, sizeof value) < 0) {
        // EAGAIN: nothing to drain. Nothing else can fail on these fds.
    }
}

class EpollPoller : public Poller {
public:
    EpollPoller() : epfd_(-1), wakefd_(-1), timerfd_(-1), armed_(kNoDeadline) {}

    ~EpollPoller() override {
        closeFd(timerfd_);
        closeFd(wakefd_);
        closeFd(epfd_);
    }

    std::error_code init() {
        epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (epfd_ < 0) return lastError();
        wakefd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wakefd_ < 0) return lastError();
        timerfd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (timerfd_ < 0) return lastError();
        // The addresses of our own descriptors mark their events.
        std::error_code ec = ctl(EPOLL_CTL_ADD, wakefd_, EPOLLIN, &wakefd_);
        if (!ec) ec = ctl(EPOLL_CTL_ADD, timerfd_, EPOLLIN, &timerfd_);
        return ec;
    }

    std::error_code add(NativeHandle handle, unsigned interest, void* context) override {
        if (context == nullptr) return std::make_error_code(std::errc::invalid_argument);
        return ctl(EPOLL_CTL_ADD, handle, toEpoll(interest), context);
    }

    std::error_code modify(NativeHandle handle, unsigned interest, void* context) override {
        if (context == nullptr) return std::make_error_code(std::errc::invalid_argument);
        return ctl(EPOLL_CTL_MOD, handle, toEpoll(interest), context);
    }

    std::error_code remove(NativeHandle handle) override {
        epoll_event unused;
        std::memset(&unused, 0, sizeof unused);
        if (::epoll_ctl(epfd_, EPOLL_CTL_DEL, handle, &unused) != 0) {
            // Closing a descriptor already removes it from epoll.
            if (errno == EBADF || errno == ENOENT) return std::error_code();
            return lastError();
        }
        return std::error_code();
    }

    int wait(PollEvent* out, int maxEvents, Nanos deadline, std::error_code& ec) override {
        if (maxEvents < 1) maxEvents = 1;
        if (buffer_.size() < static_cast<std::size_t>(maxEvents)) buffer_.resize(static_cast<std::size_t>(maxEvents));

        for (;;) {
            // The timerfd is set only when the deadline moves earlier. When it
            // moves later (a timeout restarted by every message), the old
            // setting stays: it costs one early wake-up, handled below,
            // instead of a system call per message.
            int timeoutMs = -1;
            if (deadline != kNoDeadline && deadline <= nowNs()) {
                timeoutMs = 0;
            } else if (deadline < armed_) {
                setTimer(deadline, ec);
                if (ec) return 0;
            }

            const int n = ::epoll_wait(epfd_, buffer_.data(), maxEvents, timeoutMs);
            if (n < 0) {
                if (errno != EINTR) ec = lastError();
                return 0;
            }

            int count = 0;
            bool timerFired = false;
            bool woken = false;
            for (int i = 0; i < n; ++i) {
                const epoll_event& e = buffer_[static_cast<std::size_t>(i)];
                void* ptr = e.data.ptr;
                if (ptr == &wakefd_) {
                    drain(wakefd_);
                    woken = true;
                } else if (ptr == &timerfd_) {
                    drain(timerfd_);
                    armed_ = kNoDeadline; // a one-shot timerfd disarms itself
                    timerFired = true;
                } else {
                    out[count].context = ptr;
                    out[count].events = fromEpoll(e.events);
                    ++count;
                }
            }
            // Woken only by a setting that is out of date: wait again.
            if (timerFired && count == 0 && !woken && timeoutMs != 0 && deadline > nowNs()) continue;
            return count;
        }
    }

    void wakeup() noexcept override {
        const std::uint64_t one = 1;
        if (::write(wakefd_, &one, sizeof one) < 0) {
            // EAGAIN only if the counter is saturated, which still wakes the loop.
        }
    }

    const char* name() const noexcept override { return "epoll"; }

private:
    std::error_code ctl(int op, int fd, std::uint32_t events, void* ptr) {
        epoll_event ev;
        std::memset(&ev, 0, sizeof ev);
        ev.events = events;
        ev.data.ptr = ptr;
        if (::epoll_ctl(epfd_, op, fd, &ev) != 0) return lastError();
        return std::error_code();
    }

    // Arm the timerfd for an absolute deadline.
    void setTimer(Nanos deadline, std::error_code& ec) {
        itimerspec spec;
        std::memset(&spec, 0, sizeof spec);
        spec.it_value.tv_sec = static_cast<time_t>(deadline / 1000000000);
        spec.it_value.tv_nsec = static_cast<long>(deadline % 1000000000);
        if (::timerfd_settime(timerfd_, TFD_TIMER_ABSTIME, &spec, nullptr) != 0) {
            ec = lastError();
            return;
        }
        armed_ = deadline;
    }

    int epfd_;
    int wakefd_;
    int timerfd_;
    Nanos armed_; // deadline the timerfd is armed for, or kNoDeadline
    std::vector<epoll_event> buffer_;
};

} // namespace

std::unique_ptr<Poller> createPoller(std::error_code& ec) {
    std::unique_ptr<EpollPoller> poller(new EpollPoller());
    ec = poller->init();
    if (ec) return std::unique_ptr<Poller>();
    return std::unique_ptr<Poller>(poller.release());
}

} // namespace detail
} // namespace pulse
