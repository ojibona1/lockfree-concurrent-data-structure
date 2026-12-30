#include "lf/hazard_pointers.hpp"

#include <algorithm>

namespace lf {

namespace {
// Retire at least this many nodes between scans; the effective threshold grows
// with the number of registered threads so the per-scan cost stays amortized.
constexpr std::size_t kMinRetireThreshold = 64;
}  // namespace

HazardPointers& HazardPointers::instance() {
    static HazardPointers domain;
    return domain;
}

HazardPointers::HazardPointers() = default;

HazardPointers::~HazardPointers() {
    // Shutdown path: the program is exiting and no other thread may be using
    // the domain anymore. Free every record and every deferred node.
    for (ThreadRecord* r = records_.load(std::memory_order_relaxed); r != nullptr;) {
        ThreadRecord* next = r->next.load(std::memory_order_relaxed);
        for (auto& e : r->retired) {
            e.deleter(e.ptr);
        }
        delete r;
        r = next;
    }
    for (auto& e : orphans_) {
        e.deleter(e.ptr);
    }
    orphans_.clear();
}

HazardPointers::ThreadRecord* HazardPointers::current_record() {
    static thread_local ThreadSlot slot;
    return slot.record;
}

HazardPointers::ThreadSlot::ThreadSlot()
    : record(HazardPointers::instance().register_thread()) {}

HazardPointers::ThreadSlot::~ThreadSlot() {
    // Thread exit: drop everything this thread was protecting, then hand back
    // what it had retired. The thread_local is destroyed before the static
    // domain during program shutdown, so instance() is still alive here.
    HazardPointers::instance().unregister_thread(record);
}

HazardPointers::ThreadRecord* HazardPointers::register_thread() {
    auto* rec = new ThreadRecord(this, nullptr);

    // Lock-free push onto the record list. `next` is set before publishing.
    ThreadRecord* head = records_.load(std::memory_order_relaxed);
    rec->next.store(head, std::memory_order_relaxed);
    while (!records_.compare_exchange_weak(head, rec, std::memory_order_release,
                                           std::memory_order_relaxed)) {
        rec->next.store(head, std::memory_order_relaxed);
    }
    record_count_.fetch_add(1, std::memory_order_relaxed);
    return rec;
}

void HazardPointers::unregister_thread(ThreadRecord* rec) {
    // This thread will not dereference any protected pointer again.
    for (auto& h : rec->hazard) {
        h.store(nullptr, std::memory_order_seq_cst);
    }

    if (!rec->retired.empty()) {
        // Free what we can now, e.g. nodes that only we protected.
        reclaim(rec->retired);

        // Whatever is still protected by another thread could be freed once
        // that thread finishes. Since our record's retire list dies with us,
        // move those nodes to the shared orphan list; any later scan (or the
        // domain destructor at shutdown) will pick them up.
        if (!rec->retired.empty()) {
            std::lock_guard<std::mutex> lk(orphan_mutex_);
            orphans_.insert(orphans_.end(), rec->retired.begin(), rec->retired.end());
        }
        rec->retired.clear();
    }
}

void HazardPointers::retire(ThreadRecord* rec, void* ptr, Deleter deleter) {
    rec->retired.push_back({ptr, deleter});

    const std::size_t count = record_count_.load(std::memory_order_relaxed);
    const std::size_t threshold =
        std::max(kMinRetireThreshold, kMaxHazards * 2 * count);
    if (rec->retired.size() >= threshold) {
        reclaim(rec->retired);
    }
}

void HazardPointers::flush(ThreadRecord* rec) {
    reclaim(rec->retired);
}

void HazardPointers::flush() { flush(current_record()); }

void HazardPointers::reclaim(std::vector<Retired>& list) {
    // Snapshot every published hazard pointer. Sequential consistency pairs
    // with the publishing store to make the snapshot a valid linearization
    // point for the reclamation decision.
    std::vector<void*> hazards;
    hazards.reserve(record_count_.load(std::memory_order_relaxed) * kMaxHazards);
    for (ThreadRecord* r = records_.load(std::memory_order_seq_cst); r != nullptr;
         r = r->next.load(std::memory_order_seq_cst)) {
        for (std::size_t i = 0; i < kMaxHazards; ++i) {
            void* h = r->hazard[i].load(std::memory_order_seq_cst);
            if (h != nullptr) {
                hazards.push_back(h);
            }
        }
    }

    const auto is_protected = [&hazards](void* p) {
        return std::find(hazards.begin(), hazards.end(), p) != hazards.end();
    };

    std::size_t kept = 0;
    for (std::size_t i = 0; i < list.size(); ++i) {
        Retired e = list[i];
        if (is_protected(e.ptr)) {
            list[kept++] = e;  // still in use: keep for a later scan
        } else {
            e.deleter(e.ptr);  // nobody can reach it anymore
        }
    }
    list.resize(kept);

    reclaim_orphans(hazards);
}

void HazardPointers::reclaim_orphans(const std::vector<void*>& hazards) {
    std::vector<Retired> pending;
    {
        std::lock_guard<std::mutex> lk(orphan_mutex_);
        pending.swap(orphans_);
    }
    if (pending.empty()) {
        return;
    }

    std::vector<Retired> keep;
    for (auto& e : pending) {
        if (std::find(hazards.begin(), hazards.end(), e.ptr) != hazards.end()) {
            keep.push_back(e);
        } else {
            e.deleter(e.ptr);
        }
    }

    if (!keep.empty()) {
        std::lock_guard<std::mutex> lk(orphan_mutex_);
        orphans_.insert(orphans_.end(), keep.begin(), keep.end());
    }
}

}  // namespace lf
