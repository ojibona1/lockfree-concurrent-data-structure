# Lock-Free MPMC Queue (C++17)

A lock-free FIFO queue for any number of producers and consumers, built from
scratch on the Michael & Scott algorithm, with hazard-pointer memory
reclamation. All synchronization is done with `std::atomic` and explicit memory
orderings; there are no mutexes on the fast path.

The queue itself is the classic algorithm. The interesting part is making memory
reclamation safe without locks: a node that has been unlinked may still be
dereferenced by another thread that is mid-operation, so it cannot simply be
`delete`d. This project implements a hazard-pointer domain (publication,
validation, retire lists, scans, and thread-exit handling) and uses it to free
nodes only when no thread can still reach them.

## Features

- Michael–Scott lock-free MPMC FIFO queue: `push`, `emplace`, `try_pop`
- Hazard-pointer reclamation: per-thread hazard slots and retire lists,
  periodic scans, orphan handling for threads that exit mid-reclamation
- Works with move-only and non-trivial value types (e.g. `std::unique_ptr`,
  `std::string`); payload is moved out only after the dequeue wins the head CAS
- Deliberate memory ordering: sequential consistency where the hazard protocol
  requires it, acquire/release on the queue's data path
- Cache-line-isolated `head_`/`tail_` and hazard records
- Self-contained test suite: single-threaded reference comparison, move-only
  MPMC stress, reclamation counting via live-instance tracking, short-lived
  thread stress, retire-pressure stress
- CMake build (Release by default), GitHub Actions CI
- Benchmark against a `std::mutex` + `std::deque` queue, with an honest
  analysis of where the lock-free queue wins and loses

## Requirements

- C++17 compiler (`clang++` or `g++`)
- CMake 3.16+
- POSIX threads (macOS or Linux)

## Build and test

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Build defaults to `Release` (`-O3`) if `CMAKE_BUILD_TYPE` is not set.

Sanitizer builds:

```bash
# ThreadSanitizer
cmake -S . -B build-tsan -DLF_TSAN=ON -DLF_BUILD_BENCH=OFF
cmake --build build-tsan -j
./build-tsan/queue_tests

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DLF_ASAN=ON -DLF_BUILD_BENCH=OFF
cmake --build build-asan -j
./build-asan/queue_tests
```

Benchmark (optional argument: total operations per workload, default 2,000,000):

```bash
./build/queue_bench
```

## Usage

```cpp
#include "lf/ms_queue.hpp"

lf::MSQueue<std::string> q;

q.push("hello");
q.emplace(5, 'x');                 // constructs std::string(5, 'x') in place

if (auto v = q.try_pop()) {        // v is std::optional<std::string>
    std::puts(v->c_str());
}

// Many producers and consumers:
std::thread producer([&] {
    for (int i = 0; i < 100000; ++i) q.push(std::to_string(i));
});
std::thread consumer([&] {
    while (auto v = q.try_pop()) { /* ... */ }
});
```

`try_pop()` returns `std::nullopt` when the queue is empty. The value type must
be nothrow move-constructible and nothrow destructible (enforced with
`static_assert`), so moving a payload out cannot throw midway through a dequeue.

## How it works

### The Michael–Scott queue

The queue is a singly linked list with a sentinel ("dummy") node at the head.
`head_` and `tail_` are atomic node pointers. Each node stores `std::optional<T>`
(empty only for the initial sentinel) and an atomic `next` pointer.

**Push**

1. Publish `tail_` in hazard slot 0 and re-validate it.
2. Read `tail->next`.
3. If it is `nullptr`, try to link the new node with a CAS on `tail->next`.
   On success, best-effort swing `tail_` to the new node.
4. If it is not `nullptr`, another push has linked a node but not yet swung
   `tail_`; help by CASing `tail_` forward, then retry.

A stale `tail` is safe to use: it is always a live node, and any node appended
after it is reachable through `next`. No extra validation load is needed.

**Pop**

1. Publish `head_` in hazard slot 0 and re-validate it.
2. Read `head->next` (the successor), publish it in hazard slot 1, then
   re-validate that `head` is still `head_` with a sequentially consistent load.
   The ordering matters: once the hazard is published *and* `head` is confirmed
   unchanged, `next` is reachable from the current head and therefore cannot be
   retired and freed until we clear the slot.
3. If `head == tail` and `next == nullptr`, the queue is empty.
4. If `head == tail` but `next != nullptr`, a push has appended without swinging
   `tail_`; help advance `tail_` and retry.
5. Otherwise CAS `head_` from `head` to `next`. On success, move the payload out
   of `next` (the new head), clear both hazards, and retire the old sentinel.

**Why move the payload only after winning the CAS?** A losing thread may have
speculatively read `next` but never reads its payload. Only the thread that
wins the head CAS moves the value out, so no two threads ever move from the
same `optional`. That is what makes move-only types safe.

**Linearization points:** a push takes effect at its successful CAS on
`tail->next`; a pop takes effect at its successful CAS on `head_`. That gives
FIFO order and linearizability. Both operations are lock-free: whenever an
attempt fails, some other operation has made progress (another append, a tail
swing, or a head advance), and threads help each other complete. The only
non-wait-free dependency is the allocator: nodes come from `operator new`, so
the queue is lock-free modulo the allocator (see Limitations).

### Hazard-pointer reclamation

A process-wide `lf::HazardPointers` domain handles the memory:

- **Thread records.** Each registered thread owns two hazard slots and a
  thread-local retire list (`ThreadRecord`, aligned to 64 bytes). Records are
  registered lazily through a `thread_local` slot and kept in a lock-free
  singly linked list.
- **Protect.** `protect(source)` loads the pointer, stores it in a hazard slot
  with sequential consistency, and reloads the source until both agree. This
  store/validate pair is what makes the scan safe.
- **Retire.** Unlinked nodes are pushed onto the retiring thread's list with a
  type-erased deleter. When the list reaches a threshold (at least 64, growing
  with the number of registered threads), the thread scans every record's
  hazard slots and frees only the nodes nobody protects; protected nodes stay
  for a later scan.
- **Thread exit.** A thread's `thread_local` destructor clears its hazards,
  flushes its retire list, and moves any still-protected leftovers to a shared
  orphan list, which later scans (or the domain destructor at shutdown) sweep.
- **Shutdown.** The `thread_local` record is destroyed before the static domain
  on the main thread, so the domain destructor can free every remaining record
  and deferred node.

### Ordering details

The subtle part is the interaction between "moving the payload out" and
"freeing the node". Two orderings make it safe, both tested under TSan:

- The hazard **clear is a release store**, not relaxed. A node's payload is
  moved out *after* the head CAS that publishes the node and *before* its
  hazard is cleared. A scanner that observes the cleared slot therefore
  happens-after that move; it cannot free the node while the move is still in
  flight. (An early version used a relaxed clear; TSan caught the resulting
  race, and the move-only stress test now covers it.)
- The **head unlink CAS is sequentially consistent**, as are the hazard store
  and the re-validation load in `protect`. If a scan frees a node, a thread
  that had just stored that node as a hazard must fail its validation load and
  retry; sequential consistency closes that window on weakly ordered machines.

The queue's data path otherwise uses acquire/release (`tail->next` CAS, tail
swings), which is sufficient to publish node contents and to link them.

## Correctness

Verified with the self-contained suite (`tests/test_queue.cpp`), all passing in
Release, under ThreadSanitizer, and under AddressSanitizer + UBSan:

| Test | What it checks |
|---|---|
| `empty`, `fifo` | Empty queue; strict FIFO order over 10k elements |
| `interleaved_vs_reference` | 200k random push/pop ops vs `std::deque` reference |
| `emplace_and_move_only` | `emplace`, `std::unique_ptr`, `std::string` |
| `reclamation_tracked` | Live-instance counter returns to zero after retire + flush |
| `move_only_mpmc` | 4×4 threads with `std::unique_ptr`, exact sum/count |
| `mpmc_integers` | 4 producers × 4 consumers × 50k; every value seen exactly once |
| `short_lived_threads` | Thread-exit/orphan reclamation, live-instance count zero |
| `retire_pressure` | Push/pop churn crossing the retire threshold repeatedly |

The same binary is built with `-fsanitize=thread` and `-fsanitize=address,undefined`
via the CMake options above and run in CI.

## Benchmark

Apple M2, macOS 27.2, AppleClang 21, `-O3`, 8 cores. Each cell: 2,000,000
operations, median of 3 runs. "Mop/s" is million queue operations per second.
The baseline is a `std::mutex`-protected `std::deque<int>` with the same
API shape. Mixed workload is 50% push / 50% pop per thread, starting from a
half-full queue. Single process, no background load; numbers vary across runs,
especially at 1–2 threads.

| Workload | Threads | MSQueue (Mop/s) | mutex+deque (Mop/s) | Speedup |
|---|---:|---:|---:|---:|
| push | 1 | 61.96 | 94.76 | 0.65x |
| push | 2 | 15.87 | 62.10 | 0.26x |
| push | 4 | 10.69 | 24.48 | 0.44x |
| push | 8 | 4.20 | 28.85 | 0.15x |
| pop | 1 | 58.97 | 97.61 | 0.60x |
| pop | 2 | 72.66 | 62.04 | 1.17x |
| pop | 4 | 21.07 | 24.65 | 0.85x |
| pop | 8 | 6.23 | 29.53 | 0.21x |
| mixed | 1 | 69.74 | 92.86 | 0.75x |
| mixed | 2 | 23.01 | 59.51 | 0.39x |
| mixed | 4 | 15.26 | 23.62 | 0.65x |
| mixed | 8 | 7.92 | 28.79 | 0.28x |

**How to read this.** For tiny operations, a `std::mutex`-protected deque is
the faster queue on this machine, and the gap grows with thread count. That is
expected and worth stating plainly:

- A mutex fast path is essentially one atomic RMW plus a deque push. Every
  MSQueue operation pays to publish and re-validate a hazard pointer, and under
  contention multiple threads retry CASes on the same `tail->next` / `head_`
  cache line (failed attempts are the normal case, not an exception).
- Node lifetime is per-node `new`/`delete` (the lock-free queue's allocator is
  the allocator's problem), while `std::deque` allocates in blocks.
- The property a throughput microbenchmark does not measure is **progress**:
  if a thread holding the mutex is descheduled, every producer and consumer
  blocks; a descheduled thread in this queue only delays its own operation,
  because other threads can advance `head`/`tail` for it.

The main practical next steps for throughput are a node pool/slab allocator
(removing `new`/`delete` and the allocator's internal locks from the hot path)
and lower-contention queue designs (e.g. FAA-based ring buffers, LCRQ). Adding
a pause/`yield` backoff on failed CASes was tried; it did not materially change
the numbers, so it was removed.

## Complexity and properties

| Operation | Progress | Cost |
|---|---|---|
| `push` / `emplace` | lock-free (modulo allocator), amortized | O(1) expected CAS attempts |
| `try_pop` | lock-free, amortized | O(1) expected CAS attempts + amortized retire scan |
| `retire` scan | — | O(threads × slots + retired nodes) every ≥64 retires |
| Space | — | O(queued nodes + threads + retired-not-yet-freed) |

## Project structure

```text
.
├── CMakeLists.txt
├── include/lf/
│   ├── hazard_pointers.hpp   # hazard-pointer domain API + ThreadRecord
│   └── ms_queue.hpp          # Michael–Scott queue (header-only template)
├── src/
│   └── hazard_pointers.cpp   # registry, retire lists, scans, orphan handling
├── tests/
│   └── test_queue.cpp        # correctness, reclamation, concurrency tests
├── bench/
│   └── benchmark.cpp         # MSQueue vs mutex+deque throughput
└── .github/workflows/ci.yml  # gcc/clang Release + clang TSan
```

## Limitations / next steps

- **Not reentrant.** Operations use the thread's two hazard slots. A value's
  constructor, destructor, move constructor, or the allocator must not call
  back into any `lf` structure from the same thread while an operation is in
  progress. The hazard domain is a process-wide singleton.
- **Allocator is not lock-free.** `push`/`emplace` allocate one node with
  `operator new`, and reclamation frees with `delete`. A pool/slab allocator
  would be needed for a fully lock-free hot path (and would likely help the
  benchmark).
- **No blocking operations** (`pop()` that waits), no `size()`, no iterators.
- **Thread records are never recycled.** Each thread that ever touched the
  domain keeps a small record until process shutdown (bounded by the number of
  threads ever created; freed at shutdown). The retire threshold grows with
  that count.
- **Shutdown assumes quiescence.** The domain destructor requires that all
  threads using the queue have joined; detaching a thread that outlives static
  destruction is undefined, as with most global registries.
- **Two hazard slots and a single global registry** are hard-coded for the
  queue's needs; a general-purpose domain would support per-structure slot
  allocation.
- **ABA.** Hazard pointers protect against use-after-free, not against ABA on
  arbitrary shared atomics. The queue's `next` pointers are set once and never
  reused while a node is reachable, and protected nodes cannot be freed and
  reallocated, so the algorithm as implemented is not exposed to ABA. A node
  pool that immediately recycles addresses would need a tagged-pointer scheme.
- **Not faster than a mutex for tiny ops** (see benchmark); the win is progress
  and the absence of blocking.

## References

- Maged M. Michael and Michael L. Scott, *Simple, Fast, and Practical
  Non-Blocking and Blocking Concurrent Queue Algorithms*, PODC 1996.
- Maged M. Michael, *Hazard Pointers: Safe Memory Reclamation for Lock-Free
  Objects*, IEEE Transactions on Parallel and Distributed Systems, 2004.
- Maurice Herlihy and Nir Shavit, *The Art of Multiprocessor Programming*,
  2nd edition, 2020 (hazard pointers and the Michael–Scott queue).
- Anthony Williams, *C++ Concurrency in Action*, 2nd edition, 2019 (C++ memory
  model and atomics).
