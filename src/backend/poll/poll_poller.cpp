// Portable POSIX backend: poll() (EM-12). For testing and for systems with
// neither epoll nor kqueue; select it with `make BACKEND=poll`.
//
// - poll() is level-triggered. Handles that ask for edge triggering get the
//   same contract as the AFD backend: a direction that was just reported is
//   left out of the next poll() until the caller calls rearm(). A handle with
//   every direction suspended is skipped entirely (negative fd), so a pending
//   hang-up cannot make the loop spin before the owner reads it.
// - Wake-up is a non-blocking self-pipe (EM-04).
// - Timers use the poll() timeout, rounded up to whole milliseconds, so a
//   timer never fires early.
// - Cost is O(handles) per wait(). Use epoll or kqueue in production.
#include "detail/poller.h"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstddef>
#include <unordered_map>
#include <vector>

namespace pulse {
namespace detail {

namespace {

std::error_code lastError() { return std::error_code(errno, std::system_category()); }

std::error_code setFlags(int fd) {
    const int fl = ::fcntl(fd, F_GETFL);
    if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) return lastError();
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) return lastError();
    return std::error_code();
}

#ifdef POLLRDHUP
const short kReadEvents = POLLIN | POLLRDHUP;
#else
const short kReadEvents = POLLIN;
#endif

unsigned fromPoll(short revents) {
    unsigned flags = 0;
    if (revents & (POLLIN | POLLPRI)) flags |= kPollReadable;
    if (revents & POLLOUT) flags |= kPollWritable;
    if (revents & POLLERR) flags |= kPollError;
    if (revents & POLLHUP) flags |= kPollHangup;
#ifdef POLLRDHUP
    if (revents & POLLRDHUP) flags |= kPollHangup;
#endif
    return flags;
}

class PollPoller : public Poller {
public:
    PollPoller() : next_(1) {
        pipe_[0] = -1;
        pipe_[1] = -1;
    }

    ~PollPoller() override {
        if (pipe_[0] >= 0) ::close(pipe_[0]);
        if (pipe_[1] >= 0) ::close(pipe_[1]);
    }

    std::error_code init() {
        if (::pipe(pipe_) != 0) return lastError();
        std::error_code ec = setFlags(pipe_[0]);
        if (!ec) ec = setFlags(pipe_[1]);
        if (ec) return ec;
        pollfd wake;
        wake.fd = pipe_[0];
        wake.events = POLLIN;
        wake.revents = 0;
        fds_.push_back(wake);
        entries_.push_back(Entry());
        return std::error_code();
    }

    std::error_code add(NativeHandle handle, unsigned interest, void* context) override {
        if (context == nullptr || handle < 0) return std::make_error_code(std::errc::invalid_argument);
        std::unordered_map<int, std::size_t>::iterator it = index_.find(handle);
        if (it != index_.end()) return std::make_error_code(std::errc::file_exists);
        Entry e;
        e.fd = handle;
        e.context = context;
        e.interest = interest;
        e.suspended = 0;
        index_[handle] = fds_.size();
        entries_.push_back(e);
        pollfd p;
        p.fd = handle;
        p.events = 0;
        p.revents = 0;
        fds_.push_back(p);
        refresh(fds_.size() - 1);
        return std::error_code();
    }

    std::error_code modify(NativeHandle handle, unsigned interest, void* context) override {
        if (context == nullptr) return std::make_error_code(std::errc::invalid_argument);
        std::unordered_map<int, std::size_t>::iterator it = index_.find(handle);
        if (it == index_.end()) return std::make_error_code(std::errc::no_such_file_or_directory);
        Entry& e = entries_[it->second];
        e.context = context;
        e.interest = interest;
        e.suspended &= interest;
        refresh(it->second);
        return std::error_code();
    }

    std::error_code remove(NativeHandle handle) override {
        std::unordered_map<int, std::size_t>::iterator it = index_.find(handle);
        if (it == index_.end()) return std::error_code(); // already gone
        erase(it->second);
        return std::error_code();
    }

    void rearm(NativeHandle handle, unsigned directions) override {
        std::unordered_map<int, std::size_t>::iterator it = index_.find(handle);
        if (it == index_.end()) return;
        Entry& e = entries_[it->second];
        if (!(e.suspended & directions)) return;
        e.suspended &= ~directions;
        refresh(it->second);
    }

    int wait(PollEvent* out, int maxEvents, Nanos deadline, std::error_code& ec) override {
        int timeoutMs = -1;
        if (deadline != kNoDeadline) {
            Nanos left = deadline - nowNs();
            if (left <= 0) {
                timeoutMs = 0;
            } else {
                const Nanos ms = (left + 999999) / 1000000; // round up: never early
                timeoutMs = ms > INT_MAX ? INT_MAX : static_cast<int>(ms);
            }
        }
        if (maxEvents < 1) maxEvents = 1;

        const int n = ::poll(fds_.data(), static_cast<nfds_t>(fds_.size()), timeoutMs);
        if (n < 0) {
            if (errno != EINTR) ec = lastError();
            return 0;
        }
        if (n == 0) return 0;

        if (fds_[0].revents != 0) drainWake();

        // Start where the last full batch stopped, so handles late in the
        // set are not starved when more than maxEvents are ready.
        const std::size_t total = fds_.size();
        int count = 0;
        std::vector<std::size_t> closed;
        for (std::size_t k = 0; k + 1 < total && count < maxEvents; ++k) {
            std::size_t i = 1 + (next_ - 1 + k) % (total - 1);
            pollfd& p = fds_[i];
            if (p.revents == 0) continue;
            const short revents = p.revents;
            p.revents = 0;
            if (revents & POLLNVAL) {
                // Closed without remove(): forget it, as epoll does.
                closed.push_back(i);
                continue;
            }
            Entry& e = entries_[i];
            unsigned flags = fromPoll(revents);
            flags &= e.interest | kPollError | kPollHangup;
            if (flags == 0) continue;
            if (e.interest & kPollEdgeTriggered) {
                const unsigned dirs = flags & (kPollReadable | kPollWritable);
                if (dirs != 0) {
                    e.suspended |= dirs;
                    refresh(i);
                }
            }
            out[count].context = e.context;
            out[count].events = flags;
            ++count;
            next_ = i + 1;
        }
        if (total > 1 && next_ >= total) next_ = 1;
        // Highest index first, so swap-removal keeps the others valid.
        for (std::size_t j = closed.size(); j-- > 0;) erase(closed[j]);
        return count;
    }

    void wakeup() noexcept override {
        const char one = 1;
        if (::write(pipe_[1], &one, 1) < 0) {
            // EAGAIN: the pipe is full, so the loop wakes anyway.
        }
    }

    const char* name() const noexcept override { return "poll"; }

private:
    struct Entry {
        Entry() : fd(-1), context(nullptr), interest(0), suspended(0) {}
        int fd;
        void* context;
        unsigned interest;  // PollFlags, including kPollEdgeTriggered
        unsigned suspended; // edge-triggered directions waiting for rearm()
    };

    // Recompute the pollfd for entry i from its interest and suspensions.
    void refresh(std::size_t i) {
        const Entry& e = entries_[i];
        const unsigned dirs = e.interest & (kPollReadable | kPollWritable);
        const unsigned wanted = dirs & ~e.suspended;
        pollfd& p = fds_[i];
        p.events = 0;
        if (wanted & kPollReadable) p.events |= kReadEvents;
        if (wanted & kPollWritable) p.events |= POLLOUT;
        // Every requested direction suspended: skip the descriptor, or a
        // hang-up would be reported on every wait() until rearm().
        p.fd = (dirs != 0 && wanted == 0) ? -1 - e.fd : e.fd;
    }

    void erase(std::size_t i) {
        index_.erase(entries_[i].fd);
        const std::size_t last = fds_.size() - 1;
        if (i != last) {
            fds_[i] = fds_[last];
            entries_[i] = entries_[last];
            index_[entries_[i].fd] = i;
        }
        fds_.pop_back();
        entries_.pop_back();
        if (next_ >= fds_.size()) next_ = 1;
    }

    void drainWake() {
        char buf[64];
        while (::read(pipe_[0], buf, sizeof buf) > 0) {
        }
    }

    int pipe_[2];
    std::vector<pollfd> fds_;    // [0] is the wake-up pipe
    std::vector<Entry> entries_; // parallel to fds_
    std::unordered_map<int, std::size_t> index_;
    std::size_t next_; // first index to scan on the next wait()
};

} // namespace

std::unique_ptr<Poller> createPoller(std::error_code& ec) {
    std::unique_ptr<PollPoller> poller(new PollPoller());
    ec = poller->init();
    if (ec) return std::unique_ptr<Poller>();
    return std::unique_ptr<Poller>(poller.release());
}

} // namespace detail
} // namespace pulse
