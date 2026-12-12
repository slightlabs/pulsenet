// macOS / FreeBSD backend: kqueue (EM-12, PF-02, PF-06).
//
// - Read and write interest are separate filters; EV_CLEAR gives edge
//   triggering for handles that ask for it.
// - Wake-up is an EVFILT_USER event (EM-04).
// - Timers use the kevent() timeout, which takes nanoseconds.
// - Read and write events for one handle in the same batch are merged
//   into one PollEvent, as epoll reports them.
#include "detail/poller.h"

#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <vector>

namespace pulse {
namespace detail {

namespace {

const std::uintptr_t kWakeIdent = 0;

std::error_code lastError() { return std::error_code(errno, std::system_category()); }

void setEvent(struct kevent& ev, std::uintptr_t ident, short filter, unsigned short flags, void* udata) {
    EV_SET(&ev, ident, filter, flags, 0, 0, udata);
}

class KqueuePoller : public Poller {
public:
    KqueuePoller() : kq_(-1) {}

    ~KqueuePoller() override {
        if (kq_ >= 0) ::close(kq_);
    }

    std::error_code init() {
        kq_ = ::kqueue();
        if (kq_ < 0) return lastError();
        // close-on-exec: kqueue descriptors are not inherited by fork on
        // these systems, but exec of a vfork child would still see it.
        struct kevent ev;
        setEvent(ev, kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, nullptr);
        if (::kevent(kq_, &ev, 1, nullptr, 0, nullptr) != 0) return lastError();
        return std::error_code();
    }

    std::error_code add(NativeHandle handle, unsigned interest, void* context) override {
        if (context == nullptr) return std::make_error_code(std::errc::invalid_argument);
        return apply(handle, interest, context, false);
    }

    std::error_code modify(NativeHandle handle, unsigned interest, void* context) override {
        if (context == nullptr) return std::make_error_code(std::errc::invalid_argument);
        return apply(handle, interest, context, true);
    }

    std::error_code remove(NativeHandle handle) override {
        struct kevent changes[2];
        setEvent(changes[0], static_cast<std::uintptr_t>(handle), EVFILT_READ, EV_DELETE, nullptr);
        setEvent(changes[1], static_cast<std::uintptr_t>(handle), EVFILT_WRITE, EV_DELETE, nullptr);
        // A filter that was never added fails with ENOENT; a closed
        // descriptor (already removed by the kernel) with EBADF. Neither matters.
        return submit(changes, 2, true);
    }

    int wait(PollEvent* out, int maxEvents, Nanos deadline, std::error_code& ec) override {
        timespec ts;
        timespec* timeout = nullptr;
        if (deadline != kNoDeadline) {
            Nanos left = deadline - nowNs();
            if (left < 0) left = 0;
            ts.tv_sec = static_cast<time_t>(left / 1000000000);
            ts.tv_nsec = static_cast<long>(left % 1000000000);
            timeout = &ts;
        }

        if (maxEvents < 1) maxEvents = 1;
        if (buffer_.size() < static_cast<std::size_t>(maxEvents)) buffer_.resize(static_cast<std::size_t>(maxEvents));

        const int n = ::kevent(kq_, nullptr, 0, buffer_.data(), maxEvents, timeout);
        if (n < 0) {
            if (errno != EINTR) ec = lastError();
            return 0;
        }

        int count = 0;
        for (int i = 0; i < n; ++i) {
            const struct kevent& e = buffer_[static_cast<std::size_t>(i)];
            if (e.filter == EVFILT_USER) continue; // wake-up
            if (e.udata == nullptr) continue;

            unsigned flags = 0;
            if (e.filter == EVFILT_READ) flags |= kPollReadable;
            if (e.filter == EVFILT_WRITE) flags |= kPollWritable;
            if (e.flags & EV_EOF) {
                flags |= kPollHangup;
                if (e.fflags != 0) flags |= kPollError; // socket error (e.g. connect failed)
            }
            if (e.flags & EV_ERROR) flags |= kPollError;

            // Merge with an earlier event for the same handle in this batch.
            void* context = reinterpret_cast<void*>(e.udata);
            bool merged = false;
            for (int j = count - 1; j >= 0 && j >= count - 8; --j) {
                if (out[j].context == context) {
                    out[j].events |= flags;
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                out[count].context = context;
                out[count].events = flags;
                ++count;
            }
        }
        return count;
    }

    void wakeup() noexcept override {
        struct kevent ev;
        EV_SET(&ev, kWakeIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        ::kevent(kq_, &ev, 1, nullptr, 0, nullptr);
    }

    const char* name() const noexcept override { return "kqueue"; }

private:
    std::error_code apply(NativeHandle handle, unsigned interest, void* context, bool isModify) {
        const unsigned short clear = (interest & kPollEdgeTriggered) ? EV_CLEAR : 0;
        const std::uintptr_t ident = static_cast<std::uintptr_t>(handle);
        struct kevent changes[2];
        int n = 0;
        if (interest & kPollReadable) {
            setEvent(changes[n++], ident, EVFILT_READ, EV_ADD | EV_ENABLE | clear, context);
        } else if (isModify) {
            setEvent(changes[n++], ident, EVFILT_READ, EV_DELETE, nullptr);
        }
        if (interest & kPollWritable) {
            setEvent(changes[n++], ident, EVFILT_WRITE, EV_ADD | EV_ENABLE | clear, context);
        } else if (isModify) {
            setEvent(changes[n++], ident, EVFILT_WRITE, EV_DELETE, nullptr);
        }
        if (n == 0) {
            // Error and hang-up only: kqueue reports EOF through the read
            // filter, so watch it with reads ignored by the caller.
            setEvent(changes[n++], ident, EVFILT_READ, EV_ADD | EV_ENABLE | clear, context);
        }
        return submit(changes, n, isModify);
    }

    // Apply changes and collect per-change errors (EV_RECEIPT).
    std::error_code submit(struct kevent* changes, int n, bool ignoreMissing) {
        for (int i = 0; i < n; ++i) changes[i].flags |= EV_RECEIPT;
        struct kevent results[2];
        const timespec zero = {0, 0};
        const int got = ::kevent(kq_, changes, n, results, n, &zero);
        if (got < 0) return lastError();
        for (int i = 0; i < got; ++i) {
            if (!(results[i].flags & EV_ERROR) || results[i].data == 0) continue;
            const int err = static_cast<int>(results[i].data);
            if (ignoreMissing && (err == ENOENT || err == EBADF)) continue;
            return std::error_code(err, std::system_category());
        }
        return std::error_code();
    }

    int kq_;
    std::vector<struct kevent> buffer_;
};

} // namespace

std::unique_ptr<Poller> createPoller(std::error_code& ec) {
    std::unique_ptr<KqueuePoller> poller(new KqueuePoller());
    ec = poller->init();
    if (ec) return std::unique_ptr<Poller>();
    return std::unique_ptr<Poller>(poller.release());
}

} // namespace detail
} // namespace pulse
