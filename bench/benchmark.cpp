// Throughput comparison: lf::MSQueue vs a std::mutex-protected std::deque.
//
// Each workload runs with 1, 2, 4 and 8 threads. Reported throughput counts
// queue operations (push, pop, or push+pop mixed) per second.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "lf/ms_queue.hpp"

namespace {

using Clock = std::chrono::steady_clock;

class MutexQueue {
public:
    void push(int v) {
        std::lock_guard<std::mutex> lk(m_);
        q_.push_back(v);
    }

    bool try_pop(int& out) {
        std::lock_guard<std::mutex> lk(m_);
        if (q_.empty()) {
            return false;
        }
        out = q_.front();
        q_.pop_front();
        return true;
    }

private:
    std::mutex m_;
    std::deque<int> q_;
};

// Starts `threads` workers, runs fn(tid, nthreads) on each, and returns the
// elapsed wall time in milliseconds. Workers spin on a start flag so that
// thread creation is not included in the measurement.
template <typename Fn>
double run_parallel(int threads, Fn fn) {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(threads));

    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            fn(t, threads);
        });
    }
    while (ready.load(std::memory_order_acquire) < threads) {
        std::this_thread::yield();
    }

    const auto start = Clock::now();
    go.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }
    const auto end = Clock::now();
    return std::chrono::duration<double, std::milli>(end - start).count();
}

struct Result {
    double ms;
    double mops;
};

Result measure(double ms, long long ops) {
    return {ms, static_cast<double>(ops) / ms / 1000.0};
}

Result bench_push(int threads, long long total_ops, bool use_lf) {
    if (use_lf) {
        lf::MSQueue<int> q;
        const double ms = run_parallel(threads, [&](int tid, int /*n*/) {
            const long long per = total_ops / threads;
            for (long long i = 0; i < per; ++i) {
                q.push(static_cast<int>(tid * per + i));
            }
        });
        return measure(ms, total_ops);
    }
    MutexQueue q;
    const double ms = run_parallel(threads, [&](int tid, int /*n*/) {
        const long long per = total_ops / threads;
        for (long long i = 0; i < per; ++i) {
            q.push(static_cast<int>(tid * per + i));
        }
    });
    return measure(ms, total_ops);
}

Result bench_pop(int threads, long long total_ops, bool use_lf) {
    if (use_lf) {
        lf::MSQueue<int> q;
        for (long long i = 0; i < total_ops; ++i) {
            q.push(static_cast<int>(i));
        }
        const double ms = run_parallel(threads, [&](int /*tid*/, int /*n*/) {
            const long long per = total_ops / threads;
            long long sum = 0;
            for (long long i = 0; i < per; ++i) {
                auto v = q.try_pop();
                if (v) {
                    sum += *v;
                }
            }
            // Keep the optimizer honest.
            if (sum == -1) {
                std::printf("%lld", sum);
            }
        });
        return measure(ms, total_ops);
    }
    MutexQueue q;
    for (long long i = 0; i < total_ops; ++i) {
        q.push(static_cast<int>(i));
    }
    const double ms = run_parallel(threads, [&](int /*tid*/, int /*n*/) {
        const long long per = total_ops / threads;
        long long sum = 0;
        for (long long i = 0; i < per; ++i) {
            int v = 0;
            if (q.try_pop(v)) {
                sum += v;
            }
        }
        if (sum == -1) {
            std::printf("%lld", sum);
        }
    });
    return measure(ms, total_ops);
}

// Half pushes, half pops per thread, starting from a half-full queue so the
// queue rarely empties. The initial fill is not timed.
Result bench_mixed(int threads, long long total_ops, bool use_lf) {
    if (use_lf) {
        lf::MSQueue<int> q;
        for (long long i = 0; i < total_ops / 2; ++i) {
            q.push(static_cast<int>(i));
        }
        const double ms = run_parallel(threads, [&](int tid, int /*n*/) {
            const long long per = total_ops / threads;
            long long sum = 0;
            for (long long i = 0; i < per; ++i) {
                if ((i & 1) == 0) {
                    q.push(static_cast<int>(i + tid));
                } else {
                    auto v = q.try_pop();
                    if (v) {
                        sum += *v;
                    } else {
                        q.push(0);
                    }
                }
            }
            if (sum == -1) {
                std::printf("%lld", sum);
            }
        });
        return measure(ms, total_ops);
    }
    MutexQueue q;
    for (long long i = 0; i < total_ops / 2; ++i) {
        q.push(static_cast<int>(i));
    }
    const double ms = run_parallel(threads, [&](int tid, int /*n*/) {
        const long long per = total_ops / threads;
        long long sum = 0;
        for (long long i = 0; i < per; ++i) {
            if ((i & 1) == 0) {
                q.push(static_cast<int>(i + tid));
            } else {
                int v = 0;
                if (q.try_pop(v)) {
                    sum += v;
                } else {
                    q.push(0);
                }
            }
        }
        if (sum == -1) {
            std::printf("%lld", sum);
        }
    });
    return measure(ms, total_ops);
}

}  // namespace

int main(int argc, char** argv) {
    const long long total_ops = (argc > 1) ? std::atoll(argv[1]) : 2000000LL;
    const int thread_counts[] = {1, 2, 4, 8};

    constexpr int kRepetitions = 3;
    std::printf("Operations per workload: %lld (median of %d runs per cell)\n",
                total_ops, kRepetitions);
    std::printf("%-10s %6s %14s %14s %10s\n", "workload", "threads",
                "MSQueue (Mop/s)", "mutex (Mop/s)", "speedup");
    std::printf("%s\n", std::string(58, '-').c_str());

    struct Workload {
        const char* name;
        Result (*fn)(int, long long, bool);
    };
    const Workload workloads[] = {
        {"push", bench_push},
        {"pop", bench_pop},
        {"mixed", bench_mixed},
    };

    for (const Workload& w : workloads) {
        for (int threads : thread_counts) {
            // Total ops must be divisible by the number of threads.
            long long ops = total_ops - (total_ops % threads);
            std::vector<double> lf_rates;
            std::vector<double> mt_rates;
            for (int rep = 0; rep < kRepetitions; ++rep) {
                lf_rates.push_back(w.fn(threads, ops, true).mops);
                mt_rates.push_back(w.fn(threads, ops, false).mops);
            }
            std::sort(lf_rates.begin(), lf_rates.end());
            std::sort(mt_rates.begin(), mt_rates.end());
            const double lf = lf_rates[kRepetitions / 2];
            const double mt = mt_rates[kRepetitions / 2];
            std::printf("%-10s %6d %14.2f %14.2f %9.2fx\n", w.name, threads,
                        lf, mt, lf / mt);
            std::fflush(stdout);
        }
    }
    return 0;
}
