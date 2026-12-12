#include "detail/timer_queue.h"

#include <utility>

namespace pulse {
namespace detail {

namespace {
const std::size_t kArity = 4;
}

std::uint32_t TimerQueue::allocate(bool owned) {
    std::uint32_t index;
    if (!freeList_.empty()) {
        index = freeList_.back();
        freeList_.pop_back();
    } else {
        index = static_cast<std::uint32_t>(nodes_.size());
        nodes_.emplace_back();
    }
    Node& n = nodes_[index];
    n.allocated = true;
    n.owned = owned;
    return index;
}

void TimerQueue::release(std::uint32_t index) {
    Node& n = nodes_[index];
    if (n.firing) {
        n.releasePending = true;
        disarm(index);
        return;
    }
    doRelease(index);
}

void TimerQueue::doRelease(std::uint32_t index) {
    disarm(index);
    Node& n = nodes_[index];
    n.callback = nullptr;
    n.pendingCallback = nullptr;
    n.allocated = false;
    n.periodic = false;
    n.fixedRate = false;
    n.owned = false;
    n.firing = false;
    n.releasePending = false;
    n.hasPendingCallback = false;
    n.interval = 0;
    ++n.generation;
    freeList_.push_back(index);
}

void TimerQueue::finishFiring(std::uint32_t index) {
    Node& n = nodes_[index];
    n.firing = false;
    if (n.releasePending) {
        doRelease(index);
    } else if (n.hasPendingCallback) {
        n.callback = std::move(n.pendingCallback);
        n.hasPendingCallback = false;
    }
}

void TimerQueue::setCallback(std::uint32_t index, Task callback) {
    Node& n = nodes_[index];
    if (n.firing) {
        // Replacing the callback now would destroy the callable that is running.
        n.pendingCallback = std::move(callback);
        n.hasPendingCallback = true;
    } else {
        n.callback = std::move(callback);
    }
}

void TimerQueue::arm(std::uint32_t index, Nanos deadline) {
    Node& n = nodes_[index];
    n.deadline = deadline;
    n.seq = nextSeq_++;
    if (n.heapIndex >= 0) {
        std::size_t pos = static_cast<std::size_t>(n.heapIndex);
        siftUp(pos);
        siftDown(static_cast<std::size_t>(nodes_[index].heapIndex));
    } else {
        heap_.push_back(index);
        place(heap_.size() - 1, index);
        siftUp(heap_.size() - 1);
    }
}

void TimerQueue::disarm(std::uint32_t index) {
    Node& n = nodes_[index];
    if (n.heapIndex >= 0) removeAt(static_cast<std::size_t>(n.heapIndex));
    n.seq = nextSeq_++;
}

void TimerQueue::popExpired(Nanos now, std::vector<Expired>& out) {
    while (!heap_.empty() && nodes_[heap_[0]].deadline <= now) {
        std::uint32_t index = heap_[0];
        Expired e;
        e.index = index;
        e.seq = nodes_[index].seq;
        out.push_back(e);
        removeAt(0);
    }
}

void TimerQueue::siftUp(std::size_t pos) {
    std::uint32_t index = heap_[pos];
    while (pos > 0) {
        std::size_t parent = (pos - 1) / kArity;
        if (!less(index, heap_[parent])) break;
        place(pos, heap_[parent]);
        pos = parent;
    }
    place(pos, index);
}

void TimerQueue::siftDown(std::size_t pos) {
    std::uint32_t index = heap_[pos];
    const std::size_t size = heap_.size();
    for (;;) {
        std::size_t first = kArity * pos + 1;
        if (first >= size) break;
        std::size_t last = first + kArity < size ? first + kArity : size;
        std::size_t best = first;
        for (std::size_t c = first + 1; c < last; ++c) {
            if (less(heap_[c], heap_[best])) best = c;
        }
        if (!less(heap_[best], index)) break;
        place(pos, heap_[best]);
        pos = best;
    }
    place(pos, index);
}

void TimerQueue::removeAt(std::size_t pos) {
    std::uint32_t index = heap_[pos];
    std::uint32_t last = heap_.back();
    heap_.pop_back();
    nodes_[index].heapIndex = -1;
    if (pos < heap_.size()) {
        place(pos, last);
        siftUp(pos);
        siftDown(static_cast<std::size_t>(nodes_[last].heapIndex));
    }
}

} // namespace detail
} // namespace pulse
