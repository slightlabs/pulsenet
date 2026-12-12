// Timer storage for one loop (TM-05, TM-06, PF-06, PF-08). Loop thread only.
//
// - Timer slots live in a std::deque, so a slot never moves while its
//   callback runs, even if the callback creates more timers. Freed slots are
//   reused: steady-state timer churn does not allocate.
// - Armed slots sit in a 4-ary min-heap ordered by (deadline, sequence).
//   Every arm takes a new sequence number, so timers due at the same instant
//   fire in the order they were armed (TM-05).
// - Each slot has a generation, bumped when it is freed, so stale
//   TimerHandles are detected.
#pragma once

#include "pulsenet/event_manager.h"

#include "detail/clock.h"

#include <cstdint>
#include <deque>
#include <vector>

namespace pulse {
namespace detail {

class TimerQueue {
public:
    struct Node {
        Node()
            : deadline(0), interval(0), seq(0), generation(0), heapIndex(-1), allocated(false),
              periodic(false), fixedRate(false), owned(false), firing(false), releasePending(false),
              hasPendingCallback(false) {}

        Nanos deadline;
        Nanos interval; // period, or the delay of a one-shot timer
        std::uint64_t seq;
        Task callback;
        Task pendingCallback; // replacement set while the callback was running
        std::uint32_t generation;
        std::int32_t heapIndex; // -1 when not armed
        bool allocated;
        bool periodic;
        bool fixedRate;
        bool owned; // belongs to a pulse::Timer, kept after firing
        bool firing;
        bool releasePending;
        bool hasPendingCallback;
    };

    struct Expired {
        std::uint32_t index;
        std::uint64_t seq;
    };

    TimerQueue() : nextSeq_(1) {}

    std::uint32_t allocate(bool owned);
    // Free a slot; deferred until the callback returns if it is firing.
    void release(std::uint32_t index);
    // Call after a slot's callback returns.
    void finishFiring(std::uint32_t index);
    // Set the callback, deferring the swap if the old one is running.
    void setCallback(std::uint32_t index, Task callback);

    Node& node(std::uint32_t index) { return nodes_[index]; }
    const Node& node(std::uint32_t index) const { return nodes_[index]; }

    bool valid(std::uint32_t index, std::uint32_t generation) const {
        return index < nodes_.size() && nodes_[index].allocated && nodes_[index].generation == generation;
    }

    void arm(std::uint32_t index, Nanos deadline);
    // Unschedule; also invalidates an expiry already collected for this slot.
    void disarm(std::uint32_t index);
    bool armed(std::uint32_t index) const { return nodes_[index].heapIndex >= 0; }

    Nanos nextDeadline() const { return heap_.empty() ? kNoDeadline : nodes_[heap_[0]].deadline; }
    std::size_t armedCount() const { return heap_.size(); }

    // Move every timer due at or before `now` out of the heap into `out`, in
    // firing order.
    void popExpired(Nanos now, std::vector<Expired>& out);

    // An entry from popExpired() still refers to the same, un-rearmed timer.
    bool stillDue(const Expired& e) const {
        const Node& n = nodes_[e.index];
        return n.allocated && n.seq == e.seq && n.heapIndex < 0;
    }

private:
    bool less(std::uint32_t a, std::uint32_t b) const {
        const Node& x = nodes_[a];
        const Node& y = nodes_[b];
        return x.deadline < y.deadline || (x.deadline == y.deadline && x.seq < y.seq);
    }
    void place(std::size_t pos, std::uint32_t index) {
        heap_[pos] = index;
        nodes_[index].heapIndex = static_cast<std::int32_t>(pos);
    }
    void siftUp(std::size_t pos);
    void siftDown(std::size_t pos);
    void removeAt(std::size_t pos);
    void doRelease(std::uint32_t index);

    std::deque<Node> nodes_;
    std::vector<std::uint32_t> freeList_;
    std::vector<std::uint32_t> heap_;
    std::uint64_t nextSeq_;
};

} // namespace detail
} // namespace pulse
