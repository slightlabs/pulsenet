// Lock-free multi-producer, single-consumer task queue (PF-04).
//
// Dmitry Vyukov's intrusive MPSC queue: push() is one atomic exchange plus
// one store and never blocks; pop() runs only on the loop thread. pop() can
// briefly see the queue as empty while a push() is half done; the caller
// copes with that (see EventManager::Impl::runTasks()).
#pragma once

#include "pulsenet/event_manager.h"

#include <atomic>
#include <utility>

namespace pulse {
namespace detail {

class TaskQueue {
public:
    TaskQueue() : head_(&stub_), tail_(&stub_) {}

    ~TaskQueue() {
        Task discarded;
        while (pop(discarded)) discarded = nullptr;
    }

    TaskQueue(const TaskQueue&) = delete;
    TaskQueue& operator=(const TaskQueue&) = delete;

    // Any thread.
    void push(Task task) {
        Node* node = new Node(std::move(task));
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
            delete tail;
            return true;
        }
        if (tail != head_.load(std::memory_order_acquire)) return false; // push in progress
        link(&stub_);
        next = tail->next.load(std::memory_order_acquire);
        if (next != nullptr) {
            tail_ = next;
            out = std::move(tail->task);
            delete tail;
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

    void link(Node* node) {
        node->next.store(nullptr, std::memory_order_relaxed);
        Node* prev = head_.exchange(node, std::memory_order_acq_rel);
        prev->next.store(node, std::memory_order_release);
    }

    Node stub_;
    std::atomic<Node*> head_; // producers
    Node* tail_;              // consumer
};

} // namespace detail
} // namespace pulse
