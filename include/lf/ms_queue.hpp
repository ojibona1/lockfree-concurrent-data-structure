// Michael & Scott's lock-free FIFO queue, with hazard-pointer reclamation.
//
// Reference: Maged M. Michael and Michael L. Scott, "Simple, Fast, and
// Practical Non-Blocking and Blocking Concurrent Queue Algorithms", PODC 1996.
//
// The queue keeps a sentinel ("dummy") node at the head. Nodes are appended by
// swinging tail->next, and removed by swinging head to head->next. Both
// operations are lock-free: a stalled thread never prevents others from making
// progress, though they may help it finish (a push may advance tail, a pop may
// advance tail past a lagging one).
#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <type_traits>
#include <utility>

#include "lf/hazard_pointers.hpp"

namespace lf {

template <typename T>
class MSQueue {
    static_assert(std::is_nothrow_move_constructible<T>::value,
                  "MSQueue requires a nothrow move-constructible value type");
    static_assert(std::is_nothrow_destructible<T>::value,
                  "MSQueue requires a nothrow destructible value type");

    struct Node {
        std::optional<T> value;  // empty only for the initial sentinel
        std::atomic<Node*> next{nullptr};

        Node() = default;

        explicit Node(T v) : value(std::move(v)) {}

        template <typename... Args>
        explicit Node(std::in_place_t, Args&&... args)
            : value(std::in_place, std::forward<Args>(args)...) {}
    };

    static void destroy_node(void* p) { delete static_cast<Node*>(p); }

    // Each atomic on its own cache line to avoid false sharing between the
    // producers (tail) and consumers (head).
    alignas(64) std::atomic<Node*> head_{nullptr};
    alignas(64) std::atomic<Node*> tail_{nullptr};

    void push_node(Node* node) {
        HazardPointers& hp = HazardPointers::instance();
        HazardPointers::ThreadRecord* rec = hp.current_record();

        for (;;) {
            Node* tail = hp.protect(rec, 0, tail_);
            Node* next = tail->next.load(std::memory_order_acquire);

            // `tail` may have advanced since we protected it. That is safe:
            // a stale tail is always a live node, and every node appended
            // after it is reachable through `next`. If next is non-null we
            // simply help move tail forward; if it is null, tail is the last
            // node and appending after it is still correct.
            if (next == nullptr) {
                // Claim the right to append.
                if (tail->next.compare_exchange_weak(
                        next, node, std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    // Best-effort tail swing; if it fails, someone else will
                    // fix tail (or the next push will help).
                    tail_.compare_exchange_weak(tail, node,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire);
                    hp.clear(rec, 0);
                    return;
                }
            } else {
                // tail is lagging; help advance it to the real tail.
                tail_.compare_exchange_weak(tail, next, std::memory_order_acq_rel,
                                            std::memory_order_acquire);
            }
        }
    }

public:
    MSQueue() {
        Node* sentinel = new Node();
        head_.store(sentinel, std::memory_order_relaxed);
        tail_.store(sentinel, std::memory_order_relaxed);
    }

    ~MSQueue() {
        // Requires that no operation is in flight and that no other thread is
        // concurrently accessing the queue. Every node still linked from head
        // is owned by the queue. Nodes that were already unlinked are owned by
        // the hazard-pointer domain and are freed there.
        Node* n = head_.load(std::memory_order_relaxed);
        while (n != nullptr) {
            Node* next = n->next.load(std::memory_order_relaxed);
            delete n;
            n = next;
        }
    }

    MSQueue(const MSQueue&) = delete;
    MSQueue& operator=(const MSQueue&) = delete;

    // Appends a copy/move of `value`. Safe to call concurrently from any
    // number of threads.
    void push(T value) { push_node(new Node(std::move(value))); }

    // Constructs the value in place inside the node. Safe to call concurrently
    // from any number of threads.
    template <typename... Args>
    void emplace(Args&&... args) {
        push_node(new Node(std::in_place, std::forward<Args>(args)...));
    }

    // Removes and returns the oldest value, or std::nullopt if the queue is
    // empty. Safe to call concurrently from any number of threads.
    //
    // The payload is moved out only after the dequeue wins the head CAS, so a
    // losing thread never reads (or moves from) a value it did not take.
    [[nodiscard]] std::optional<T> try_pop() {
        HazardPointers& hp = HazardPointers::instance();
        HazardPointers::ThreadRecord* rec = hp.current_record();

        for (;;) {
            // Protect the current head before touching its `next`.
            Node* head = hp.protect(rec, 0, head_);
            Node* tail = tail_.load(std::memory_order_acquire);
            Node* next = head->next.load(std::memory_order_acquire);

            // Publish the successor before validating `head`, then re-check
            // that head is still the structure's head. If both hold, `next`
            // is guaranteed to be in the queue, hence alive, until we clear
            // the hazard.
            hp.protect_value(rec, 1, next);
            if (head != head_.load(std::memory_order_seq_cst)) {
                continue;  // head moved; retry with fresh head/next
            }

            if (head == tail) {
                if (next == nullptr) {
                    // head == tail and tail has no successor: empty.
                    hp.clear(rec, 0);
                    hp.clear(rec, 1);
                    return std::nullopt;
                }
                // A push has appended a node but has not swung tail yet.
                tail_.compare_exchange_weak(tail, next,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire);
                continue;
            }

            // head != tail. Because tail is always reachable from head, this
            // implies next != nullptr, so next->value is engaged.
            if (head_.compare_exchange_weak(head, next, std::memory_order_seq_cst,
                                            std::memory_order_acquire)) {
                // `head` is the old sentinel; `next` is the new head and now
                // belongs to us. Still protected: move the payload out, then
                // drop the protection on `next` and retire the old sentinel.
                T value = std::move(*next->value);
                hp.clear(rec, 1);
                hp.clear(rec, 0);
                hp.retire(rec, head, &destroy_node);
                return value;
            }
            // CAS failed: another thread removed head. Loop with the updated
            // head value; hazards will be re-published next iteration.
        }
    }
};

}  // namespace lf
