// Self-contained test suite for lf::MSQueue.
//
// Build with -DLF_TSAN=ON or -DLF_ASAN=ON and run the same binary under the
// sanitizer; the stress tests are sized to be slow enough to expose races and
// reclaim bugs while still finishing quickly in a normal Release build.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lf/hazard_pointers.hpp"
#include "lf/ms_queue.hpp"

namespace {

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "\nCHECK failed at %s:%d: %s\n", __FILE__, \
                         __LINE__, #cond);                                 \
            std::abort();                                                  \
        }                                                                  \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        const auto check_a = (a);                                            \
        const auto check_b = (b);                                            \
        if (!(check_a == check_b)) {                                         \
            std::fprintf(stderr,                                             \
                         "\nCHECK_EQ failed at %s:%d: %s != %s\n", __FILE__, \
                         __LINE__, #a, #b);                                 \
            std::abort();                                                    \
        }                                                                    \
    } while (0)

// Counts live instances so we can prove every node/value is eventually freed.
struct Tracked {
    static std::atomic<int> live;

    std::string data;

    explicit Tracked(std::string s) : data(std::move(s)) {
        live.fetch_add(1, std::memory_order_relaxed);
    }
    Tracked(Tracked&& other) noexcept : data(std::move(other.data)) {
        live.fetch_add(1, std::memory_order_relaxed);
    }
    Tracked(const Tracked&) = delete;
    Tracked& operator=(const Tracked&) = delete;
    ~Tracked() { live.fetch_sub(1, std::memory_order_relaxed); }
};

std::atomic<int> Tracked::live{0};

void test_empty() {
    lf::MSQueue<int> q;
    CHECK(!q.try_pop().has_value());
    CHECK(!q.try_pop().has_value());
}

void test_fifo() {
    lf::MSQueue<int> q;
    for (int i = 0; i < 10000; ++i) {
        q.push(i);
    }
    for (int i = 0; i < 10000; ++i) {
        auto v = q.try_pop();
        CHECK(v.has_value());
        CHECK_EQ(*v, i);
    }
    CHECK(!q.try_pop().has_value());
}

void test_interleaved() {
    lf::MSQueue<int> q;
    int next_push = 0;
    std::deque<int> expected;
    std::mt19937 rng(12345);
    std::uniform_int_distribution<int> coin(0, 1);

    for (int op = 0; op < 200000; ++op) {
        const bool do_pop = !expected.empty() && coin(rng) == 0;
        if (do_pop) {
            auto v = q.try_pop();
            CHECK(v.has_value());
            CHECK_EQ(*v, expected.front());
            expected.pop_front();
        } else {
            q.push(next_push);
            expected.push_back(next_push);
            ++next_push;
        }
    }
    while (!expected.empty()) {
        auto v = q.try_pop();
        CHECK(v.has_value());
        CHECK_EQ(*v, expected.front());
        expected.pop_front();
    }
    CHECK(!q.try_pop().has_value());
}

void test_emplace_and_move_only() {
    lf::MSQueue<std::unique_ptr<int>> q;
    for (int i = 0; i < 100; ++i) {
        q.push(std::make_unique<int>(i));
    }
    for (int i = 0; i < 100; ++i) {
        auto v = q.try_pop();
        CHECK(v.has_value());
        CHECK(v->get() != nullptr);
        CHECK_EQ(**v, i);
    }
    CHECK(!q.try_pop().has_value());

    lf::MSQueue<std::string> s;
    s.emplace(5, 'x');
    auto v = s.try_pop();
    CHECK(v.has_value());
    CHECK_EQ(*v, std::string(5, 'x'));
}

void test_reclamation_tracked() {
    CHECK_EQ(Tracked::live.load(), 0);
    {
        lf::MSQueue<Tracked> q;
        for (int i = 0; i < 2000; ++i) {
            q.emplace("item-" + std::to_string(i));
        }
        for (int i = 0; i < 1000; ++i) {
            auto v = q.try_pop();
            CHECK(v.has_value());
            CHECK_EQ(v->data, "item-" + std::to_string(i));
        }
        // 1000 values still live inside the queue, plus retired nodes whose
        // payloads are moved-from.
        CHECK(Tracked::live.load() > 0);
    }
    // Queue destroyed: linked nodes are gone. Retired nodes are owned by the
    // hazard-pointer domain and must be released by a scan.
    lf::HazardPointers::instance().flush();
    CHECK_EQ(Tracked::live.load(), 0);
}

void test_move_only_mpmc() {
    const int threads = 4;
    const int per_thread = 20000;
    lf::MSQueue<std::unique_ptr<int>> q;

    std::vector<std::thread> ts;
    std::atomic<long long> sum{0};
    std::atomic<int> popped{0};

    for (int t = 0; t < threads; ++t) {
        ts.emplace_back([&, t] {
            for (int i = 0; i < per_thread; ++i) {
                q.push(std::make_unique<int>(t * per_thread + i));
            }
        });
    }
    for (int c = 0; c < threads; ++c) {
        ts.emplace_back([&] {
            int got = 0;
            while (got < per_thread) {
                auto v = q.try_pop();
                if (v) {
                    CHECK(v->get() != nullptr);
                    sum.fetch_add(**v, std::memory_order_relaxed);
                    popped.fetch_add(1, std::memory_order_relaxed);
                    ++got;
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    for (auto& th : ts) {
        th.join();
    }

    const int total = threads * per_thread;
    CHECK_EQ(popped.load(), total);
    CHECK_EQ(sum.load(), 1LL * total * (total - 1) / 2);
    CHECK(!q.try_pop().has_value());
}

void test_mpmc_integers() {
    const int producers = 4;
    const int consumers = 4;
    const int rounds = 2;

    for (int round = 0; round < rounds; ++round) {
        const int per_producer = 50000;
        const int total = producers * per_producer;

        lf::MSQueue<int> q;
        std::vector<std::atomic<int>> hits(total);
        for (auto& h : hits) {
            h.store(0, std::memory_order_relaxed);
        }
        std::atomic<int> produced{0};
        std::atomic<long long> sum{0};
        std::vector<std::thread> ts;

        for (int p = 0; p < producers; ++p) {
            ts.emplace_back([&, p] {
                for (int i = 0; i < per_producer; ++i) {
                    q.push(p * per_producer + i);
                }
                produced.fetch_add(per_producer, std::memory_order_release);
            });
        }
        for (int c = 0; c < consumers; ++c) {
            ts.emplace_back([&] {
                for (;;) {
                    auto v = q.try_pop();
                    if (v) {
                        hits[static_cast<std::size_t>(*v)].fetch_add(1, std::memory_order_relaxed);
                        sum.fetch_add(*v, std::memory_order_relaxed);
                        continue;
                    }
                    if (produced.load(std::memory_order_acquire) == total) {
                        // All pushes finished and the queue looked empty. One
                        // more pop makes sure we did not race with a producer
                        // that had not published its completion yet.
                        auto again = q.try_pop();
                        if (!again) {
                            break;
                        }
                        hits[static_cast<std::size_t>(*again)].fetch_add(1, std::memory_order_relaxed);
                        sum.fetch_add(*again, std::memory_order_relaxed);
                    } else {
                        std::this_thread::yield();
                    }
                }
            });
        }
        for (auto& th : ts) {
            th.join();
        }

        for (int i = 0; i < total; ++i) {
            CHECK_EQ(hits[static_cast<std::size_t>(i)].load(), 1);
        }
        CHECK_EQ(sum.load(), 1LL * total * (total - 1) / 2);
        CHECK(!q.try_pop().has_value());
    }
}

void test_short_lived_threads() {
    // Exercises thread-exit reclamation: a thread that retires nodes and then
    // exits has its retire list flushed and (for nodes another thread still
    // protects) moved to the domain's orphan list.
    CHECK_EQ(Tracked::live.load(), 0);
    {
        lf::MSQueue<Tracked> q;
        for (int round = 0; round < 10; ++round) {
            const int threads = 4;
            const int per_thread = 500;
            std::vector<std::thread> ts;
            for (int t = 0; t < threads; ++t) {
                ts.emplace_back([&, t] {
                    for (int i = 0; i < per_thread; ++i) {
                        q.emplace("t" + std::to_string(t) + "-" + std::to_string(i));
                    }
                    int got = 0;
                    while (got < per_thread) {
                        auto v = q.try_pop();
                        if (v) {
                            CHECK(!v->data.empty());
                            ++got;
                        } else {
                            std::this_thread::yield();
                        }
                    }
                });
            }
            for (auto& th : ts) {
                th.join();
            }
        }
        CHECK(!q.try_pop().has_value());
        lf::HazardPointers::instance().flush();
    }
    lf::HazardPointers::instance().flush();
    CHECK_EQ(Tracked::live.load(), 0);
}

void test_retire_pressure() {
    // Many short-lived nodes, so the retire list crosses its scan threshold
    // repeatedly and nodes must be reused safely.
    const int threads = 4;
    const int per_thread = 50000;
    lf::MSQueue<int> q;
    std::atomic<long long> sum{0};
    std::atomic<int> popped{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t) {
        ts.emplace_back([&, t] {
            int got = 0;
            for (int i = 0; i < per_thread; ++i) {
                q.push(t * per_thread + i);
                auto v = q.try_pop();
                if (v) {
                    sum.fetch_add(*v, std::memory_order_relaxed);
                    popped.fetch_add(1, std::memory_order_relaxed);
                    ++got;
                }
            }
            while (got < per_thread) {
                auto v = q.try_pop();
                if (v) {
                    sum.fetch_add(*v, std::memory_order_relaxed);
                    popped.fetch_add(1, std::memory_order_relaxed);
                    ++got;
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    for (auto& th : ts) {
        th.join();
    }
    const int total = threads * per_thread;
    CHECK_EQ(popped.load(), total);
    // Producers each pushed exactly per_thread items, but a thread may also
    // pop items pushed by others; the sum of everything popped is the sum of
    // everything pushed (all items were consumed exactly once).
    CHECK_EQ(sum.load(), 1LL * total * (total - 1) / 2);
    CHECK(!q.try_pop().has_value());
}

struct TestCase {
    const char* name;
    void (*fn)();
};

}  // namespace

int main() {
    const TestCase tests[] = {
        {"empty", test_empty},
        {"fifo", test_fifo},
        {"interleaved_vs_reference", test_interleaved},
        {"emplace_and_move_only", test_emplace_and_move_only},
        {"reclamation_tracked", test_reclamation_tracked},
        {"move_only_mpmc", test_move_only_mpmc},
        {"mpmc_integers", test_mpmc_integers},
        {"short_lived_threads", test_short_lived_threads},
        {"retire_pressure", test_retire_pressure},
    };

    for (const TestCase& t : tests) {
        std::printf("[ RUN ] %s\n", t.name);
        std::fflush(stdout);
        t.fn();
        std::printf("[ OK  ] %s\n", t.name);
        std::fflush(stdout);
    }
    std::printf("All %zu tests passed.\n", sizeof(tests) / sizeof(tests[0]));
    return 0;
}
