// Lock-free multi-producer, single-consumer task queue (PF-04).
//
// Dmitry Vyukov's intrusive MPSC queue: push() is one atomic exchange plus
// one store and never blocks; pop() runs only on the loop thread. pop() can
// briefly see the queue as empty while a push() is half done; the caller
// copes with that (see EventManager::Impl::runTasks()).
//
// Popped nodes are kept (up to a limit) for pushes from the loop thread
// itself, so a loop that posts to itself allocates nothing in the steady
// state (PF-01). Both ends of that list belong to the loop thread.
#pragma once

#include "pulsenet/event_manager.h"

#include <atomic>
#include <cstddef>
#include <utility>

namespace pulse {
namespace detail {

class TaskQueue {
public:
    TaskQueue() : tail_(&stub_), free_(nullptr), freeCount_(0), pad_(), head_(&stub_) { (void)pad_; }

    ~TaskQueue() {
        Task discarded;
        while (pop(discarded)) discarded = nullptr;
        while (free_ != nullptr) delete takeFree();
    }

    TaskQueue(const TaskQueue&) = delete;
    TaskQueue& operator=(const TaskQueue&) = delete;

    // Any thread.
    void push(Task task) {
        Node* node = new Node(std::move(task));
        link(node);
    }

    // Loop thread only: same queue and order as push(), reusing a node.
    void pushLocal(Task task) {
        if (free_ == nullptr) {
            push(std::move(task));
            return;
        }
        Node* node = takeFree();
        node->task = std::move(task);
        link(node);
    }

    // Loop thread only. False when empty or when the next push is incomplete.
    bool pop(Task& out) {
        Node* tail = tail_;
        Node* next = tail->next.load(std::memory_order_acquire);
        if (tail == &stub_) {
            if (next == nullptr) return false;
            tail_ = next;
            tail = next;
            next = next->next.load(std::memory_order_acquire);
        }
        if (next != nullptr) {
            tail_ = next;
            out = std::move(tail->task);
            recycle(tail);
            return true;
        }
        if (tail != head_.load(std::memory_order_acquire)) return false; // push in progress
        link(&stub_);
        next = tail->next.load(std::memory_order_acquire);
        if (next != nullptr) {
            tail_ = next;
            out = std::move(tail->task);
            recycle(tail);
            return true;
        }
        return false;
    }

private:
    struct Node {
        Node() : next(nullptr) {}
        explicit Node(Task t) : next(nullptr), task(std::move(t)) {}
        std::atomic<Node*> next;
        Task task;
    };

    static const std::size_t kMaxFree = 256;

    Node* takeFree() {
        Node* node = free_;
        free_ = node->next.load(std::memory_order_relaxed);
        --freeCount_;
        return node;
    }
    // `node` has been popped: its task is moved out and no producer refers to it.
    void recycle(Node* node) {
        if (freeCount_ >= kMaxFree) {
            delete node;
            return;
        }
        node->task = nullptr;
        node->next.store(free_, std::memory_order_relaxed);
        free_ = node;
        ++freeCount_;
    }

    void link(Node* node) {
        node->next.store(nullptr, std::memory_order_relaxed);
        Node* prev = head_.exchange(node, std::memory_order_acq_rel);
        prev->next.store(node, std::memory_order_release);
    }

    // Consumer side, then producer side a cache line away (PF-09).
    Node* tail_;
    Node* free_;
    std::size_t freeCount_;
    char pad_[64];
    Node stub_;
    std::atomic<Node*> head_;
};

} // namespace detail
} // namespace pulse
