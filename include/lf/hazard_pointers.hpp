// Process-wide hazard-pointer domain used for safe memory reclamation.
//
// A lock-free data structure unlinks a node from its shared structure with an
// atomic instruction, but another thread may still be holding a raw pointer to
// that node. Hazard pointers solve the problem:
//
//   1. Before dereferencing a shared pointer, a thread publishes it in one of
//      its hazard slots and re-validates it against the source atomic.
//   2. A node that has been unlinked is "retired"; it is freed only once a scan
//      of every thread's hazard slots finds nobody protecting it.
//
// The domain is a process-wide singleton: every thread that touches any
// lock-free structure in this library shares the same registry, and each
// thread owns a fixed number of hazard slots (kMaxHazards). A thread's retire
// list is thread-local; its leftovers are flushed when the thread exits.
#pragma once

#include <atomic>
#include <cstddef>
#include <mutex>
#include <vector>

namespace lf {

class HazardPointers {
public:
    // Slot 0 protects "head"/"tail"; slot 1 protects the successor node.
    static constexpr std::size_t kMaxHazards = 2;

    using Deleter = void (*)(void*);

    struct Retired {
        void* ptr;
        Deleter deleter;
    };

    // Per-thread state. Owned by the domain and kept in the linked list of
    // records for the lifetime of the process; `retired` is only touched by
    // the owning thread.
    struct alignas(64) ThreadRecord {
        std::atomic<void*> hazard[kMaxHazards];
        std::atomic<ThreadRecord*> next;
        std::vector<Retired> retired;
        HazardPointers* domain;

        ThreadRecord(HazardPointers* d, ThreadRecord* n) : next(n), domain(d) {
            for (auto& h : hazard) {
                h.store(nullptr, std::memory_order_relaxed);
            }
        }

        ThreadRecord(const ThreadRecord&) = delete;
        ThreadRecord& operator=(const ThreadRecord&) = delete;
    };

    // Registered lazily, on first use, through a thread_local static.
    struct ThreadSlot {
        ThreadRecord* record;

        ThreadSlot();
        ~ThreadSlot();

        ThreadSlot(const ThreadSlot&) = delete;
        ThreadSlot& operator=(const ThreadSlot&) = delete;
    };

    static HazardPointers& instance();

    // Returns this thread's record, registering it on first use.
    ThreadRecord* current_record();

    // Loads *source, publishes the value in `slot`, and re-loads *source until
    // both agree. The returned pointer is safe to dereference until the slot
    // is cleared. Sequential consistency on the store and the re-load is what
    // makes a concurrent scan either see the hazard or observe the unlink.
    template <typename T>
    T* protect(ThreadRecord* rec, std::size_t slot,
               const std::atomic<T*>& source) {
        T* p = source.load(std::memory_order_acquire);
        for (;;) {
            rec->hazard[slot].store(p, std::memory_order_seq_cst);
            T* again = source.load(std::memory_order_seq_cst);
            if (again == p) {
                return p;
            }
            p = again;
        }
    }

    // Publishes a pointer that was read out of an already-protected node.
    // The caller must re-validate the source (typically by re-loading the
    // structure's head) before dereferencing the result.
    void protect_value(ThreadRecord* rec, std::size_t slot, void* p) {
        rec->hazard[slot].store(p, std::memory_order_seq_cst);
    }

    // Release, not relaxed: the payload of a node is moved out *after* the
    // head CAS that publishes the node and *before* its hazard is cleared.
    // A scanner that observes the cleared slot must happen-after that move,
    // otherwise it could free the node while the move is still in flight.
    void clear(ThreadRecord* rec, std::size_t slot) {
        rec->hazard[slot].store(nullptr, std::memory_order_release);
    }

    // Hands an unlinked node to the domain. It is freed during a later scan
    // once no hazard slots reference it.
    void retire(ThreadRecord* rec, void* ptr, Deleter deleter);

    // Immediately releases everything this thread has retired that is not
    // protected by some other thread, and sweeps the orphan list.
    void flush(ThreadRecord* rec);

    // Frees whatever can be freed right now on the calling thread. Intended for
    // tests and for showing a clean leak count at shutdown.
    void flush();

private:
    HazardPointers();
    ~HazardPointers();

    ThreadRecord* register_thread();
    void unregister_thread(ThreadRecord* rec);

    // Frees unprotected entries in `list`; keeps protected ones in place.
    void reclaim(std::vector<Retired>& list);

    // Turns previously orphaned entries (from exited threads) into frees.
    void reclaim_orphans(const std::vector<void*>& hazards);

    std::atomic<ThreadRecord*> records_{nullptr};
    std::atomic<std::size_t> record_count_{0};

    std::mutex orphan_mutex_;
    std::vector<Retired> orphans_;
};

}  // namespace lf
