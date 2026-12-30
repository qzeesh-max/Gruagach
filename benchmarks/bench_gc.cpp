#include "gruagach/gruagach.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

template <typename T>
inline void do_not_optimize(const T& value) noexcept {
    asm volatile("" : : "r,m"(value) : "memory");
}

inline double elapsed_ms(Clock::time_point a, Clock::time_point b) noexcept {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

inline double elapsed_us(Clock::time_point a, Clock::time_point b) noexcept {
    return std::chrono::duration<double, std::micro>(b - a).count();
}

template <typename T>
double percentile(std::vector<T> vals, double p) {
    if (vals.empty()) {
        return 0.0;
    }
    std::sort(vals.begin(), vals.end());
    const double idx = p * static_cast<double>(vals.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(idx);
    const std::size_t hi = std::min(lo + 1, vals.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return static_cast<double>(vals[lo]) * (1.0 - frac) + static_cast<double>(vals[hi]) * frac;
}

std::string detect_os() {
#if defined(_WIN32)
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr) {
        return "Windows (Wine)";
    }
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#elif defined(__linux__)
    return "Linux";
#else
    return "Unknown";
#endif
}

std::string detect_arch() {
#if defined(__aarch64__)
    return "arm64";
#elif defined(__x86_64__)
    return "x86_64";
#else
    return "unknown";
#endif
}

std::string detect_build_mode() {
#if defined(NDEBUG)
    return "Release";
#else
    return "Debug";
#endif
}

std::string detect_compiler() {
    std::ostringstream oss;
    oss << "GCC " << __GNUC__ << "." << __GNUC_MINOR__ << "." << __GNUC_PATCHLEVEL__;
    return oss.str();
}

struct SmallObj {
    std::uint64_t data[8]{};
    explicit SmallObj(std::uint64_t v) { data[0] = v; }
};

struct LargeObj {
    std::byte buf[32 * 1024]{};
    explicit LargeObj(std::byte v) { buf[0] = v; }
};

struct LinkNode {
    std::uint64_t canary = 0x123456789ABCDEF0ULL;
    GC_PTR(LinkNode) next;
    std::uint64_t pad[2]{};
};

struct CycleNode {
    int id = 0;
    GC_MANAGED std::vector<CycleNode*> edges;
    explicit CycleNode(int i) : id(i) {}
};

struct StackItem {
    StackItem* next = nullptr;
    std::uint64_t value = 0;
};

class MutexStack {
public:
    void push(StackItem* node) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        node->next = head_;
        head_ = node;
    }

    StackItem* pop() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        StackItem* n = head_;
        if (n != nullptr) {
            head_ = n->next;
            n->next = nullptr;
        }
        return n;
    }

private:
    std::mutex mu_;
    StackItem* head_ = nullptr;
};

[[gnu::noinline]] void scrub_stack() {
    volatile std::uintptr_t buf[512]{};
    asm volatile("" : : "r"(buf) : "memory");
}

struct GcReclaimTiming {
    double free_ms = 0.0;
    double stw_us = 0.0;
    double delete_dispatch_ms = 0.0;
    std::size_t collected = 0;
    std::size_t bytes_reclaimed = 0;
};

inline GcReclaimTiming measure_gc_reclaim(gruagach::Collector& gc,
                                          std::size_t expected_objects,
                                          const char* bench_name) {
    const auto f0 = Clock::now();
    if (!gc.collect_async()) {
        std::fprintf(stderr, "ERROR: collect_async() failed in %s\n", bench_name);
        std::exit(1);
    }
    gc.wait_for_collection();
    const auto st = gc.last_stats();
    const auto d0 = Clock::now();
    const std::size_t deleted = gc.process_deletes();
    const auto f1 = Clock::now();

    if (deleted != expected_objects) {
        std::fprintf(stderr, "WARN [%s]: expected %zu reclaimed objects, got %zu (live=%zu)\n",
                     bench_name, expected_objects, deleted, st.live_objects);
    }
    return GcReclaimTiming{
        .free_ms = elapsed_ms(f0, f1),
        .stw_us = static_cast<double>(st.stw_pause_us),
        .delete_dispatch_ms = elapsed_ms(d0, f1),
        .collected = deleted,
        .bytes_reclaimed = st.bytes_reclaimed,
    };
}

struct AllocResult {
    std::string label;
    std::size_t objects = 0;
    double alloc_ms = 0.0;
    double alloc_ops_per_sec = 0.0;
    double alloc_ns_per_op = 0.0;
    double free_ms = 0.0;
    double free_ops_per_sec = 0.0;
    double free_ns_per_op = 0.0;
    double total_ms = 0.0;
    double total_ops_per_sec = 0.0;
    double total_ns_per_op = 0.0;
    double stw_us = 0.0;
    double delete_dispatch_ms = 0.0;
};

inline AllocResult finalize_alloc_result(const char* name,
                                         std::size_t objects,
                                         int rounds,
                                         double sum_alloc_ms,
                                         double sum_free_ms,
                                         double sum_stw_us,
                                         double sum_delete_ms) {
    const double n = static_cast<double>(objects);
    const double alloc_ms = sum_alloc_ms / rounds;
    const double free_ms = sum_free_ms / rounds;
    const double total_ms = alloc_ms + free_ms;
    return AllocResult{
        .label = name,
        .objects = objects,
        .alloc_ms = alloc_ms,
        .alloc_ops_per_sec = alloc_ms > 0.0 ? n / (alloc_ms / 1000.0) : 0.0,
        .alloc_ns_per_op = (alloc_ms * 1e6) / n,
        .free_ms = free_ms,
        .free_ops_per_sec = free_ms > 0.0 ? n / (free_ms / 1000.0) : 0.0,
        .free_ns_per_op = (free_ms * 1e6) / n,
        .total_ms = total_ms,
        .total_ops_per_sec = total_ms > 0.0 ? n / (total_ms / 1000.0) : 0.0,
        .total_ns_per_op = (total_ms * 1e6) / n,
        .stw_us = sum_stw_us / rounds,
        .delete_dispatch_ms = sum_delete_ms / rounds,
    };
}

[[gnu::noinline]] void alloc_small_gc_batch(std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        auto* p = GC_NEW(SmallObj, i);
        do_not_optimize(p);
    }
}

[[gnu::noinline]] void alloc_large_gc_batch(std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        auto* p = GC_NEW(LargeObj, static_cast<std::byte>(i & 0xFF));
        do_not_optimize(p);
    }
}

std::vector<AllocResult> bench_alloc_small(gruagach::Collector& gc) {
    constexpr std::size_t kObjects = 50000;
    constexpr int kRounds = 5;

    std::vector<AllocResult> out;

    // Gruagach GC (alloc isolated from async collect + delete dispatch)
    {
        alloc_small_gc_batch(kObjects);
        scrub_stack();
        (void)measure_gc_reclaim(gc, kObjects, "gruagach_gc warmup");

        double sum_a = 0.0, sum_f = 0.0, sum_stw = 0.0, sum_del = 0.0;
        for (int r = 0; r < kRounds; ++r) {
            const auto a0 = Clock::now();
            alloc_small_gc_batch(kObjects);
            const auto a1 = Clock::now();
            scrub_stack();
            const auto rec = measure_gc_reclaim(gc, kObjects, "gruagach_gc");
            sum_a += elapsed_ms(a0, a1);
            sum_f += rec.free_ms;
            sum_stw += rec.stw_us;
            sum_del += rec.delete_dispatch_ms;
        }
        out.push_back(finalize_alloc_result("gruagach_gc", kObjects, kRounds, sum_a, sum_f, sum_stw, sum_del));
    }

    // raw new / delete
    {
        auto run_once = [&](double& a_ms, double& f_ms) {
            std::vector<SmallObj*> v;
            v.reserve(kObjects);
            const auto a0 = Clock::now();
            for (std::size_t i = 0; i < kObjects; ++i) {
                v.push_back(new SmallObj(i));
            }
            const auto a1 = Clock::now();
            do_not_optimize(v.data());
            const auto f0 = Clock::now();
            for (auto* p : v) {
                do_not_optimize(p);
                delete p;
            }
            const auto f1 = Clock::now();
            a_ms = elapsed_ms(a0, a1);
            f_ms = elapsed_ms(f0, f1);
        };
        double a = 0.0, f = 0.0, sum_a = 0.0, sum_f = 0.0;
        run_once(a, f);
        for (int r = 0; r < kRounds; ++r) {
            run_once(a, f);
            sum_a += a;
            sum_f += f;
        }
        out.push_back(finalize_alloc_result("raw_new_delete", kObjects, kRounds, sum_a, sum_f, 0.0, sum_f));
    }

    // std::make_unique
    {
        auto run_once = [&](double& a_ms, double& f_ms) {
            std::vector<std::unique_ptr<SmallObj>> v;
            v.reserve(kObjects);
            const auto a0 = Clock::now();
            for (std::size_t i = 0; i < kObjects; ++i) {
                v.push_back(std::make_unique<SmallObj>(i));
            }
            const auto a1 = Clock::now();
            do_not_optimize(v.data());
            const auto f0 = Clock::now();
            v.clear();
            const auto f1 = Clock::now();
            a_ms = elapsed_ms(a0, a1);
            f_ms = elapsed_ms(f0, f1);
        };
        double a = 0.0, f = 0.0, sum_a = 0.0, sum_f = 0.0;
        run_once(a, f);
        for (int r = 0; r < kRounds; ++r) {
            run_once(a, f);
            sum_a += a;
            sum_f += f;
        }
        out.push_back(finalize_alloc_result("make_unique", kObjects, kRounds, sum_a, sum_f, 0.0, sum_f));
    }

    // std::make_shared
    {
        auto run_once = [&](double& a_ms, double& f_ms) {
            std::vector<std::shared_ptr<SmallObj>> v;
            v.reserve(kObjects);
            const auto a0 = Clock::now();
            for (std::size_t i = 0; i < kObjects; ++i) {
                v.push_back(std::make_shared<SmallObj>(i));
            }
            const auto a1 = Clock::now();
            do_not_optimize(v.data());
            const auto f0 = Clock::now();
            v.clear();
            const auto f1 = Clock::now();
            a_ms = elapsed_ms(a0, a1);
            f_ms = elapsed_ms(f0, f1);
        };
        double a = 0.0, f = 0.0, sum_a = 0.0, sum_f = 0.0;
        run_once(a, f);
        for (int r = 0; r < kRounds; ++r) {
            run_once(a, f);
            sum_a += a;
            sum_f += f;
        }
        out.push_back(finalize_alloc_result("make_shared", kObjects, kRounds, sum_a, sum_f, 0.0, sum_f));
    }

    return out;
}

std::vector<AllocResult> bench_alloc_large(gruagach::Collector& gc) {
    constexpr std::size_t kObjects = 256;
    constexpr int kRounds = 5;

    std::vector<AllocResult> out;

    {
        alloc_large_gc_batch(kObjects);
        scrub_stack();
        (void)measure_gc_reclaim(gc, kObjects, "gruagach_gc_large warmup");

        double sum_a = 0.0, sum_f = 0.0, sum_stw = 0.0, sum_del = 0.0;
        for (int r = 0; r < kRounds; ++r) {
            const auto a0 = Clock::now();
            alloc_large_gc_batch(kObjects);
            const auto a1 = Clock::now();
            scrub_stack();
            const auto rec = measure_gc_reclaim(gc, kObjects, "gruagach_gc_large");
            sum_a += elapsed_ms(a0, a1);
            sum_f += rec.free_ms;
            sum_stw += rec.stw_us;
            sum_del += rec.delete_dispatch_ms;
        }
        out.push_back(finalize_alloc_result("gruagach_gc_large", kObjects, kRounds, sum_a, sum_f, sum_stw, sum_del));
    }

    {
        auto run_once = [&](double& a_ms, double& f_ms) {
            std::vector<LargeObj*> v;
            v.reserve(kObjects);
            const auto a0 = Clock::now();
            for (std::size_t i = 0; i < kObjects; ++i) {
                v.push_back(new LargeObj(static_cast<std::byte>(i & 0xFF)));
            }
            const auto a1 = Clock::now();
            do_not_optimize(v.data());
            const auto f0 = Clock::now();
            for (auto* p : v) {
                do_not_optimize(p);
                delete p;
            }
            const auto f1 = Clock::now();
            a_ms = elapsed_ms(a0, a1);
            f_ms = elapsed_ms(f0, f1);
        };
        double a = 0.0, f = 0.0, sum_a = 0.0, sum_f = 0.0;
        run_once(a, f);
        for (int r = 0; r < kRounds; ++r) {
            run_once(a, f);
            sum_a += a;
            sum_f += f;
        }
        out.push_back(finalize_alloc_result("raw_new_delete_large", kObjects, kRounds, sum_a, sum_f, 0.0, sum_f));
    }

    return out;
}

struct StackBenchResult {
    int threads = 0;
    std::size_t total_ops = 0;
    double treiber_ops_per_sec = 0.0;
    double mutex_ops_per_sec = 0.0;
    double treiber_ns_per_op = 0.0;
    double mutex_ns_per_op = 0.0;
    double speedup = 0.0;
};

StackBenchResult bench_stack_contention(int num_threads) {
    constexpr std::size_t kOpsPerThread = 100000;
    constexpr int kRounds = 5;
    const std::size_t total_ops = static_cast<std::size_t>(num_threads) * kOpsPerThread * 2;

    std::vector<StackItem> pool(static_cast<std::size_t>(num_threads) * 16);

    auto measure_treiber = [&]() {
        gruagach::TreiberStack<StackItem, &StackItem::next> stack;
        const auto t0 = Clock::now();
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            threads.emplace_back([&, t]() {
                StackItem* item = &pool[static_cast<std::size_t>(t) * 16];
                for (std::size_t i = 0; i < kOpsPerThread; ++i) {
                    stack.push(item);
                    StackItem* popped = stack.pop();
                    if (popped != nullptr) {
                        item = popped;
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        const auto t1 = Clock::now();
        return elapsed_ms(t0, t1);
    };

    auto measure_mutex = [&]() {
        MutexStack stack;
        const auto t0 = Clock::now();
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            threads.emplace_back([&, t]() {
                StackItem* item = &pool[static_cast<std::size_t>(t) * 16];
                for (std::size_t i = 0; i < kOpsPerThread; ++i) {
                    stack.push(item);
                    StackItem* popped = stack.pop();
                    if (popped != nullptr) {
                        item = popped;
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        const auto t1 = Clock::now();
        return elapsed_ms(t0, t1);
    };

    // Warmup
    (void)measure_treiber();
    (void)measure_mutex();

    double t_ms = 0.0;
    double m_ms = 0.0;
    for (int r = 0; r < kRounds; ++r) {
        t_ms += measure_treiber();
        m_ms += measure_mutex();
    }
    t_ms /= kRounds;
    m_ms /= kRounds;

    StackBenchResult res{};
    res.threads = num_threads;
    res.total_ops = total_ops;
    res.treiber_ops_per_sec = static_cast<double>(total_ops) / (t_ms / 1000.0);
    res.mutex_ops_per_sec = static_cast<double>(total_ops) / (m_ms / 1000.0);
    res.treiber_ns_per_op = (t_ms * 1e6) / static_cast<double>(total_ops);
    res.mutex_ns_per_op = (m_ms * 1e6) / static_cast<double>(total_ops);
    res.speedup = res.treiber_ops_per_sec / res.mutex_ops_per_sec;
    return res;
}

struct HeapScaleResult {
    std::size_t live_objects = 0;
    double stw_p50_us = 0.0;
    double stw_p95_us = 0.0;
    double stw_max_us = 0.0;
    double total_p50_us = 0.0;
    double total_p95_us = 0.0;
    double trace_objs_per_sec = 0.0;
};

[[gnu::noinline]] HeapScaleResult measure_heap_size(gruagach::Collector& gc, std::size_t live_n) {
    LinkNode* volatile head = nullptr;
    for (std::size_t i = 0; i < live_n; ++i) {
        auto* node = GC_NEW(LinkNode);
        node->next = head;
        head = node;
    }

    // Warmup cycle
    (void)gc.collect();

    std::vector<double> stw_us;
    std::vector<double> total_us;
    for (int i = 0; i < 5; ++i) {
        const auto st = gc.collect();
        stw_us.push_back(static_cast<double>(st.stw_pause_us));
        total_us.push_back(static_cast<double>(st.total_time_us));
    }
    do_not_optimize(head);

    HeapScaleResult r{};
    r.live_objects = live_n;
    r.stw_p50_us = percentile(stw_us, 0.50);
    r.stw_p95_us = percentile(stw_us, 0.95);
    r.stw_max_us = *std::max_element(stw_us.begin(), stw_us.end());
    r.total_p50_us = percentile(total_us, 0.50);
    r.total_p95_us = percentile(total_us, 0.95);
    r.trace_objs_per_sec = static_cast<double>(live_n) / (r.total_p50_us / 1e6);
    return r;
}

std::vector<HeapScaleResult> bench_heap_scaling(gruagach::Collector& gc) {
    const std::size_t sizes[] = {1000, 10000, 50000, 100000};
    std::vector<HeapScaleResult> results;
    for (std::size_t sz : sizes) {
        results.push_back(measure_heap_size(gc, sz));
        scrub_stack();
        gc.collect();
    }
    return results;
}

struct SyncVsAsyncResult {
    std::size_t live_objects = 50000;
    int cycles = 10;
    double sync_wall_ms = 0.0;
    double async_wall_ms = 0.0;
    double sync_mutator_iters_per_sec = 0.0;
    double async_mutator_iters_per_sec = 0.0;
    double sync_pause_p50_us = 0.0;
    double async_stw_p50_us = 0.0;
};

[[gnu::noinline]] SyncVsAsyncResult bench_sync_vs_async(gruagach::Collector& gc) {
    constexpr std::size_t kLive = 50000;
    constexpr int kCycles = 10;

    LinkNode* volatile head = nullptr;
    for (std::size_t i = 0; i < kLive; ++i) {
        auto* n = GC_NEW(LinkNode);
        n->next = head;
        head = n;
    }

    auto mutator_work = []() {
        volatile std::uint64_t acc = 0;
        for (int i = 0; i < 200000; ++i) {
            acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
        }
        do_not_optimize(acc);
    };

    // Sync mode: mutator stops for the full collect() call.
    std::vector<double> sync_pauses;
    const auto s0 = Clock::now();
    for (int c = 0; c < kCycles; ++c) {
        const auto p0 = Clock::now();
        (void)gc.collect();
        const auto p1 = Clock::now();
        sync_pauses.push_back(elapsed_us(p0, p1));
        mutator_work();
    }
    const auto s1 = Clock::now();

    // Async mode: mutator executes CPU work concurrently while the forked child traces.
    std::vector<double> async_stws;
    const auto a0 = Clock::now();
    for (int c = 0; c < kCycles; ++c) {
        if (gc.collect_async()) {
            const auto st = gc.last_stats();
            (void)st;
            mutator_work();
            gc.wait_for_collection();
            async_stws.push_back(static_cast<double>(gc.last_stats().stw_pause_us));
            gc.process_deletes();
        }
    }
    const auto a1 = Clock::now();
    do_not_optimize(head);

    SyncVsAsyncResult r{};
    r.live_objects = kLive;
    r.cycles = kCycles;
    r.sync_wall_ms = elapsed_ms(s0, s1);
    r.async_wall_ms = elapsed_ms(a0, a1);
    r.sync_mutator_iters_per_sec = static_cast<double>(kCycles) / (r.sync_wall_ms / 1000.0);
    r.async_mutator_iters_per_sec = static_cast<double>(kCycles) / (r.async_wall_ms / 1000.0);
    r.sync_pause_p50_us = percentile(sync_pauses, 0.50);
    r.async_stw_p50_us = percentile(async_stws, 0.50);
    return r;
}

struct MtScaleResult {
    int threads = 0;
    double alloc_ops_per_sec = 0.0;
    double stw_p50_us = 0.0;
    double stw_max_us = 0.0;
    std::size_t collected_objects = 0;
};

MtScaleResult bench_multithreaded(gruagach::Collector& gc, int num_threads) {
    constexpr int kChainLen = 16;
    constexpr int kCycles = 15;

    std::atomic<bool> stop{false};
    std::atomic<std::size_t> alloc_ops{0};
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(num_threads));

    const auto t0 = Clock::now();
    for (int w = 0; w < num_threads; ++w) {
        workers.emplace_back([&]() {
            LinkNode* head = nullptr;
            for (int i = 0; i < kChainLen; ++i) {
                auto* n = GC_NEW(LinkNode);
                n->next = head;
                head = n;
            }
            while (!stop.load(std::memory_order_acquire)) {
                for (int i = 0; i < 16; ++i) {
                    auto* trash = GC_NEW(SmallObj, static_cast<std::uint64_t>(i));
                    do_not_optimize(trash);
                }
                alloc_ops.fetch_add(16, std::memory_order_relaxed);
                for (LinkNode* c = head; c != nullptr; c = c->next) {
                    do_not_optimize(c->canary);
                }
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            do_not_optimize(head);
        });
    }

    std::vector<double> stw_us;
    std::size_t collected = 0;
    for (int c = 0; c < kCycles; ++c) {
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        const auto st = gc.collect();
        stw_us.push_back(static_cast<double>(st.stw_pause_us));
        collected += st.collected_objects;
    }

    stop.store(true, std::memory_order_release);
    for (auto& th : workers) th.join();
    const auto t1 = Clock::now();

    scrub_stack();
    collected += gc.collect().collected_objects;

    MtScaleResult r{};
    r.threads = num_threads;
    r.alloc_ops_per_sec = static_cast<double>(alloc_ops.load()) / (elapsed_ms(t0, t1) / 1000.0);
    r.stw_p50_us = percentile(stw_us, 0.50);
    r.stw_max_us = *std::max_element(stw_us.begin(), stw_us.end());
    r.collected_objects = collected;
    return r;
}

struct CyclicResult {
    std::size_t nodes = 10000;
    double alloc_ms = 0.0;
    double alloc_objs_per_sec = 0.0;
    double free_ms = 0.0;
    double free_objs_per_sec = 0.0;
    double stw_p50_us = 0.0;
    double delete_dispatch_ms = 0.0;
    double total_ms = 0.0;
    std::size_t bytes_reclaimed = 0;
};

[[gnu::noinline]] void alloc_cyclic_graph(std::size_t count) {
    std::vector<CycleNode*> nodes;
    nodes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        nodes.push_back(GC_NEW(CycleNode, static_cast<int>(i)));
    }
    for (std::size_t i = 0; i < count; ++i) {
        nodes[i]->edges.push_back(nodes[(i + 1) % count]);
        nodes[i]->edges.push_back(nodes[(i + 7) % count]);
        nodes[i]->edges.push_back(nodes[(i + count / 2) % count]);
    }
}

CyclicResult bench_cyclic_reclamation(gruagach::Collector& gc) {
    constexpr std::size_t kNodes = 10000;
    constexpr int kRounds = 5;

    // Warmup
    alloc_cyclic_graph(kNodes);
    scrub_stack();
    (void)measure_gc_reclaim(gc, kNodes, "cyclic warmup");

    double sum_alloc = 0.0;
    double sum_free = 0.0;
    double sum_del = 0.0;
    std::vector<double> stws;
    std::size_t bytes = 0;
    for (int r = 0; r < kRounds; ++r) {
        const auto a0 = Clock::now();
        alloc_cyclic_graph(kNodes);
        const auto a1 = Clock::now();
        scrub_stack();
        const auto rec = measure_gc_reclaim(gc, kNodes, "cyclic_reclamation");
        sum_alloc += elapsed_ms(a0, a1);
        sum_free += rec.free_ms;
        sum_del += rec.delete_dispatch_ms;
        stws.push_back(rec.stw_us);
        bytes = rec.bytes_reclaimed;
    }

    const double alloc_ms = sum_alloc / kRounds;
    const double free_ms = sum_free / kRounds;
    return CyclicResult{
        .nodes = kNodes,
        .alloc_ms = alloc_ms,
        .alloc_objs_per_sec = static_cast<double>(kNodes) / (alloc_ms / 1000.0),
        .free_ms = free_ms,
        .free_objs_per_sec = static_cast<double>(kNodes) / (free_ms / 1000.0),
        .stw_p50_us = percentile(stws, 0.50),
        .delete_dispatch_ms = sum_del / kRounds,
        .total_ms = alloc_ms + free_ms,
        .bytes_reclaimed = bytes,
    };
}

struct StackRealisticResult {
    int threads = 0;
    double treiber_ops_per_sec = 0.0;
    double mutex_ops_per_sec = 0.0;
    double treiber_p99_ns = 0.0;
    double mutex_p99_ns = 0.0;
    double treiber_fairness = 1.0;
    double mutex_fairness = 1.0;
    double speedup = 0.0;
};

StackRealisticResult bench_stack_realistic(int num_threads) {
    constexpr std::size_t kOpsPerThread = 50000;
    const std::size_t total_ops = static_cast<std::size_t>(num_threads) * kOpsPerThread * 2;
    std::vector<StackItem> pool(static_cast<std::size_t>(num_threads) * 16);

    auto do_work = [](std::uint64_t& state) noexcept {
        for (int w = 0; w < 64; ++w) {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        }
        do_not_optimize(state);
    };

    auto run_impl = [&](auto& stack, double& ops_sec, double& p99_ns, double& fairness) {
        std::vector<double> thread_ms(static_cast<std::size_t>(num_threads), 0.0);
        std::vector<std::vector<double>> samples(static_cast<std::size_t>(num_threads));
        for (auto& s : samples) s.reserve(kOpsPerThread / 64 + 4);

        const auto t0 = Clock::now();
        std::vector<std::thread> ths;
        ths.reserve(static_cast<std::size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            ths.emplace_back([&, t]() {
                StackItem* item = &pool[static_cast<std::size_t>(t) * 16];
                std::uint64_t rng = static_cast<std::uint64_t>(t + 1) * 0x9E3779B97F4A7C15ULL;
                const auto wt0 = Clock::now();
                for (std::size_t i = 0; i < kOpsPerThread; ++i) {
                    if ((i & 63) == 0) {
                        const auto o0 = Clock::now();
                        stack.push(item);
                        StackItem* popped = stack.pop();
                        const auto o1 = Clock::now();
                        if (popped != nullptr) item = popped;
                        samples[static_cast<std::size_t>(t)].push_back(elapsed_us(o0, o1) * 500.0);
                    } else {
                        stack.push(item);
                        StackItem* popped = stack.pop();
                        if (popped != nullptr) item = popped;
                    }
                    do_work(rng);
                }
                const auto wt1 = Clock::now();
                thread_ms[static_cast<std::size_t>(t)] = elapsed_ms(wt0, wt1);
            });
        }
        for (auto& th : ths) th.join();
        const auto t1 = Clock::now();

        const double wall_ms = elapsed_ms(t0, t1);
        ops_sec = static_cast<double>(total_ops) / (wall_ms / 1000.0);

        std::vector<double> all_samples;
        for (const auto& s : samples) {
            all_samples.insert(all_samples.end(), s.begin(), s.end());
        }
        p99_ns = percentile(all_samples, 0.99);

        const double min_ms = *std::min_element(thread_ms.begin(), thread_ms.end());
        const double max_ms = *std::max_element(thread_ms.begin(), thread_ms.end());
        fairness = min_ms > 0.0 ? max_ms / min_ms : 1.0;
    };

    StackRealisticResult res{};
    res.threads = num_threads;
    {
        gruagach::TreiberStack<StackItem, &StackItem::next> ts;
        run_impl(ts, res.treiber_ops_per_sec, res.treiber_p99_ns, res.treiber_fairness);
    }
    {
        MutexStack ms;
        run_impl(ms, res.mutex_ops_per_sec, res.mutex_p99_ns, res.mutex_fairness);
    }
    res.speedup = res.mutex_ops_per_sec > 0.0 ? res.treiber_ops_per_sec / res.mutex_ops_per_sec : 0.0;
    return res;
}

[[gnu::noinline]] void alloc_tlab_worker(std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        auto* p = GC_NEW(SmallObj, i);
        do_not_optimize(p);
    }
}

struct TlabBurstResult {
    int threads = 0;
    std::size_t total_objects = 0;
    double gc_alloc_ms = 0.0;
    double gc_alloc_ops_per_sec = 0.0;
    double gc_alloc_ns_per_op = 0.0;
    double gc_free_ms = 0.0;
    double gc_free_ops_per_sec = 0.0;
    double gc_free_ns_per_op = 0.0;
    double gc_stw_us = 0.0;
    double gc_delete_ms = 0.0;
    double raw_alloc_ms = 0.0;
    double raw_alloc_ops_per_sec = 0.0;
    double raw_alloc_ns_per_op = 0.0;
    double raw_free_ms = 0.0;
    double raw_free_ops_per_sec = 0.0;
    double raw_free_ns_per_op = 0.0;
    double shared_alloc_ms = 0.0;
    double shared_alloc_ops_per_sec = 0.0;
    double shared_alloc_ns_per_op = 0.0;
    double shared_free_ms = 0.0;
    double shared_free_ops_per_sec = 0.0;
    double shared_free_ns_per_op = 0.0;
    double gc_alloc_scaling_vs_1t = 1.0;
};

TlabBurstResult bench_tlab_mt_burst(gruagach::Collector& gc, int num_threads, double base_1t_alloc_ops) {
    constexpr std::size_t kPerThread = 25000;
    const std::size_t total = static_cast<std::size_t>(num_threads) * kPerThread;

    auto run_gc = [&](double& alloc_ms, GcReclaimTiming& rec) {
        std::atomic<int> ready{0};
        std::atomic<bool> go_alloc{false};
        std::atomic<int> alloc_done{0};

        std::vector<std::thread> ths;
        ths.reserve(static_cast<std::size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            ths.emplace_back([&]() {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go_alloc.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                alloc_tlab_worker(kPerThread);
                alloc_done.fetch_add(1, std::memory_order_acq_rel);
            });
        }
        while (ready.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto a0 = Clock::now();
        go_alloc.store(true, std::memory_order_release);
        while (alloc_done.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto a1 = Clock::now();
        for (auto& th : ths) th.join();
        alloc_ms = elapsed_ms(a0, a1);

        scrub_stack();
        rec = measure_gc_reclaim(gc, total, "tlab_mt_alloc_burst");
    };

    auto run_raw = [&](double& alloc_ms, double& free_ms) {
        std::atomic<int> ready{0};
        std::atomic<bool> go_alloc{false};
        std::atomic<int> alloc_done{0};
        std::atomic<bool> go_free{false};
        std::atomic<int> free_done{0};

        std::vector<std::thread> ths;
        ths.reserve(static_cast<std::size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            ths.emplace_back([&]() {
                std::vector<SmallObj*> v;
                v.reserve(kPerThread);
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go_alloc.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (std::size_t i = 0; i < kPerThread; ++i) {
                    v.push_back(new SmallObj(i));
                }
                do_not_optimize(v.data());
                alloc_done.fetch_add(1, std::memory_order_acq_rel);

                while (!go_free.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (auto* p : v) {
                    do_not_optimize(p);
                    delete p;
                }
                free_done.fetch_add(1, std::memory_order_acq_rel);
            });
        }
        while (ready.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto a0 = Clock::now();
        go_alloc.store(true, std::memory_order_release);
        while (alloc_done.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto a1 = Clock::now();
        const auto f0 = Clock::now();
        go_free.store(true, std::memory_order_release);
        while (free_done.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto f1 = Clock::now();
        for (auto& th : ths) th.join();
        alloc_ms = elapsed_ms(a0, a1);
        free_ms = elapsed_ms(f0, f1);
    };

    auto run_shared = [&](double& alloc_ms, double& free_ms) {
        std::atomic<int> ready{0};
        std::atomic<bool> go_alloc{false};
        std::atomic<int> alloc_done{0};
        std::atomic<bool> go_free{false};
        std::atomic<int> free_done{0};

        std::vector<std::thread> ths;
        ths.reserve(static_cast<std::size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            ths.emplace_back([&]() {
                std::vector<std::shared_ptr<SmallObj>> v;
                v.reserve(kPerThread);
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go_alloc.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (std::size_t i = 0; i < kPerThread; ++i) {
                    v.push_back(std::make_shared<SmallObj>(i));
                }
                do_not_optimize(v.data());
                alloc_done.fetch_add(1, std::memory_order_acq_rel);

                while (!go_free.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                v.clear();
                free_done.fetch_add(1, std::memory_order_acq_rel);
            });
        }
        while (ready.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto a0 = Clock::now();
        go_alloc.store(true, std::memory_order_release);
        while (alloc_done.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto a1 = Clock::now();
        const auto f0 = Clock::now();
        go_free.store(true, std::memory_order_release);
        while (free_done.load(std::memory_order_acquire) < num_threads) {
            std::this_thread::yield();
        }
        const auto f1 = Clock::now();
        for (auto& th : ths) th.join();
        alloc_ms = elapsed_ms(a0, a1);
        free_ms = elapsed_ms(f0, f1);
    };

    // Warmup
    {
        double a = 0.0, f = 0.0;
        GcReclaimTiming rec{};
        run_gc(a, rec);
        run_raw(a, f);
        run_shared(a, f);
    }

    constexpr int kRounds = 3;
    double ga = 0.0, gf = 0.0, gstw = 0.0, gdel = 0.0;
    double ra = 0.0, rf = 0.0, sa = 0.0, sf = 0.0;
    for (int r = 0; r < kRounds; ++r) {
        double a = 0.0, f = 0.0;
        GcReclaimTiming rec{};
        run_gc(a, rec);
        ga += a;
        gf += rec.free_ms;
        gstw += rec.stw_us;
        gdel += rec.delete_dispatch_ms;

        run_raw(a, f);
        ra += a;
        rf += f;

        run_shared(a, f);
        sa += a;
        sf += f;
    }
    ga /= kRounds;
    gf /= kRounds;
    gstw /= kRounds;
    gdel /= kRounds;
    ra /= kRounds;
    rf /= kRounds;
    sa /= kRounds;
    sf /= kRounds;

    const double n = static_cast<double>(total);
    const double gc_alloc_ops = ga > 0.0 ? n / (ga / 1000.0) : 0.0;
    return TlabBurstResult{
        .threads = num_threads,
        .total_objects = total,
        .gc_alloc_ms = ga,
        .gc_alloc_ops_per_sec = gc_alloc_ops,
        .gc_alloc_ns_per_op = (ga * 1e6) / n,
        .gc_free_ms = gf,
        .gc_free_ops_per_sec = gf > 0.0 ? n / (gf / 1000.0) : 0.0,
        .gc_free_ns_per_op = (gf * 1e6) / n,
        .gc_stw_us = gstw,
        .gc_delete_ms = gdel,
        .raw_alloc_ms = ra,
        .raw_alloc_ops_per_sec = ra > 0.0 ? n / (ra / 1000.0) : 0.0,
        .raw_alloc_ns_per_op = (ra * 1e6) / n,
        .raw_free_ms = rf,
        .raw_free_ops_per_sec = rf > 0.0 ? n / (rf / 1000.0) : 0.0,
        .raw_free_ns_per_op = (rf * 1e6) / n,
        .shared_alloc_ms = sa,
        .shared_alloc_ops_per_sec = sa > 0.0 ? n / (sa / 1000.0) : 0.0,
        .shared_alloc_ns_per_op = (sa * 1e6) / n,
        .shared_free_ms = sf,
        .shared_free_ops_per_sec = sf > 0.0 ? n / (sf / 1000.0) : 0.0,
        .shared_free_ns_per_op = (sf * 1e6) / n,
        .gc_alloc_scaling_vs_1t = base_1t_alloc_ops > 0.0 ? gc_alloc_ops / base_1t_alloc_ops : 1.0,
    };
}

template <std::size_t PayloadBytes>
struct SizedMixNode {
    std::byte payload[PayloadBytes]{};
    GC_PTR(SizedMixNode<32>) next_small;
    GC_MANAGED std::vector<void*> refs;
    std::optional<GC_PTR(SizedMixNode<32>)> opt_ref;
};

struct MixedWorkloadResult {
    std::size_t total_objects = 0;
    double alloc_ms = 0.0;
    double alloc_ops_per_sec = 0.0;
    double free_ms = 0.0;
    double free_ops_per_sec = 0.0;
    double delete_dispatch_ms = 0.0;
    double total_ms = 0.0;
    double stw_p50_us = 0.0;
    std::size_t bytes_reclaimed = 0;
};

[[gnu::noinline]] void alloc_mixed_batch() {
    constexpr std::size_t kGroups = 2000;
    std::vector<SizedMixNode<32>*> anchors;
    anchors.reserve(kGroups);
    for (std::size_t i = 0; i < kGroups; ++i) {
        auto* n32 = GC_NEW(SizedMixNode<32>);
        auto* n128 = GC_NEW(SizedMixNode<128>);
        auto* n512 = GC_NEW(SizedMixNode<512>);
        auto* n2k = GC_NEW(SizedMixNode<2048>);
        auto* n8k = GC_NEW(SizedMixNode<8192>);
        n128->next_small = n32;
        n512->refs.push_back(n128);
        n2k->opt_ref = GC_PTR(SizedMixNode<32>)(n32);
        n8k->refs.push_back(n2k);
        n8k->refs.push_back(n512);
        anchors.push_back(n32);
    }
    for (std::size_t i = 0; i < 32; ++i) {
        auto* big = GC_NEW(LargeObj, static_cast<std::byte>(i));
        do_not_optimize(big);
    }
    do_not_optimize(anchors.data());
}

MixedWorkloadResult bench_mixed_size_workload(gruagach::Collector& gc) {
    constexpr std::size_t kObjects = 2000 * 5 + 32;
    constexpr int kRounds = 5;

    // Warmup
    alloc_mixed_batch();
    scrub_stack();
    (void)measure_gc_reclaim(gc, kObjects, "mixed warmup");

    double sum_alloc = 0.0;
    double sum_free = 0.0;
    double sum_del = 0.0;
    std::vector<double> stws;
    std::size_t bytes = 0;
    for (int r = 0; r < kRounds; ++r) {
        const auto a0 = Clock::now();
        alloc_mixed_batch();
        const auto a1 = Clock::now();
        scrub_stack();
        const auto rec = measure_gc_reclaim(gc, kObjects, "mixed_size_workload");
        sum_alloc += elapsed_ms(a0, a1);
        sum_free += rec.free_ms;
        sum_del += rec.delete_dispatch_ms;
        stws.push_back(rec.stw_us);
        bytes = rec.bytes_reclaimed;
    }

    const double alloc_ms = sum_alloc / kRounds;
    const double free_ms = sum_free / kRounds;
    return MixedWorkloadResult{
        .total_objects = kObjects,
        .alloc_ms = alloc_ms,
        .alloc_ops_per_sec = static_cast<double>(kObjects) / (alloc_ms / 1000.0),
        .free_ms = free_ms,
        .free_ops_per_sec = static_cast<double>(kObjects) / (free_ms / 1000.0),
        .delete_dispatch_ms = sum_del / kRounds,
        .total_ms = alloc_ms + free_ms,
        .stw_p50_us = percentile(stws, 0.50),
        .bytes_reclaimed = bytes,
    };
}

struct AutoFastPathResult {
    std::string label;
    double ns_per_op = 0.0;
    double ops_per_sec = 0.0;
};

struct AutoSweepResult {
    std::string label;
    std::uint64_t total_ops = 0;
    double wall_ms = 0.0;
    double ops_per_sec = 0.0;
    double peak_heap_mb = 0.0;
    std::uint64_t cycles = 0;
    double stw_p50_us = 0.0;
    double stw_max_us = 0.0;
    std::uint64_t bytes_reclaimed = 0;
};

struct AutoMtResult {
    int threads = 0;
    std::uint64_t total_ops = 0;
    double wall_ms = 0.0;
    double ops_per_sec = 0.0;
    double peak_heap_mb = 0.0;
    std::uint64_t cycles = 0;
};

struct ChurnObj {
    std::uint64_t payload[8]{};
    GC_PTR(ChurnObj) next = nullptr;
    explicit ChurnObj(std::uint64_t v = 0) { payload[0] = v; }
};

struct ChurnMedObj {
    std::uint64_t payload[48]{};  // ~384B payload -> 512B block
    GC_PTR(ChurnMedObj) next = nullptr;
    explicit ChurnMedObj(std::uint64_t v = 0) { payload[0] = v; }
};

gruagach::CollectorConfig make_manual_bench_cfg() {
    gruagach::CollectorConfig cfg{};
    cfg.drain_on_exit = true;
    cfg.ordered_destruction = true;
    cfg.auto_mode = gruagach::AutoCollectMode::Disabled;
    cfg.auto_collect_threshold_bytes = 0;
    cfg.enable_os_memory_pressure = false;
    cfg.max_gc_interval_ms = 0;
    cfg.log.level = gruagach::GcLogLevel::Off;
    return cfg;
}

std::vector<AutoFastPathResult> bench_auto_fast_path(gruagach::Collector& gc) {
    constexpr std::size_t kCount = 50000;
    constexpr int kRounds = 5;

    auto measure = [&](const std::string& label, const gruagach::CollectorConfig& cfg) {
        gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
        gc.configure(cfg);
        gc.wait_for_collection();
        gc.drain_all();

        std::vector<double> ns_samples;
        ns_samples.reserve(kRounds);
        for (int r = 0; r < kRounds; ++r) {
            std::vector<SmallObj*> ptrs;
            ptrs.reserve(kCount);
            const auto t0 = Clock::now();
            for (std::size_t i = 0; i < kCount; ++i) {
                ptrs.push_back(GC_NEW(SmallObj, i));
            }
            const auto t1 = Clock::now();
            do_not_optimize(ptrs.data());
            const double ms = elapsed_ms(t0, t1);
            ns_samples.push_back((ms * 1'000'000.0) / static_cast<double>(kCount));
            ptrs.clear();
            gc.wait_for_collection();
            gc.drain_all();
        }
        const double ns = percentile(ns_samples, 0.50);
        return AutoFastPathResult{
            .label = label,
            .ns_per_op = ns,
            .ops_per_sec = 1'000'000'000.0 / ns,
        };
    };

    std::vector<AutoFastPathResult> out;
    out.push_back(measure("Manual (Disabled)", make_manual_bench_cfg()));

    auto cfg_async = make_manual_bench_cfg();
    cfg_async.auto_mode = gruagach::AutoCollectMode::Async;
    cfg_async.min_heap_bytes = 64 * 1024 * 1024;  // Isolate pure fast-path overhead
    cfg_async.heap_growth_percent = 100;
    out.push_back(measure("Auto Async (GOGC=100)", cfg_async));

    auto cfg_os = cfg_async;
    cfg_os.enable_os_memory_pressure = true;
    cfg_os.memory_pressure_poll_ms = 250;
    out.push_back(measure("Auto Async + OS Press", cfg_os));

    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();
    return out;
}

AutoSweepResult run_auto_sweep_case(gruagach::Collector& gc,
                                    const std::string& label,
                                    gruagach::CollectorConfig cfg,
                                    bool sim_pressure,
                                    gruagach::MemoryPressureLevel pressure_level) {
    constexpr std::size_t kTotalAllocs = 200'000;
    constexpr std::size_t kWindow = 4'000;  // Keeps ~20% live across sliding ring (approx ~1.2 MB live)

    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();

    gc.configure(cfg);
    if (sim_pressure) {
        gc.simulate_memory_pressure(pressure_level, true);
    }

    const std::uint64_t base_triggers = gc.auto_trigger_count();
    const std::uint64_t base_cycle = gc.cycle_count();
    std::size_t peak_bytes = 0;
    std::vector<double> stw_samples;
    std::uint64_t reclaimed = 0;
    std::uint64_t last_seen_cycle = base_cycle;

    // Sliding window keeps objects reachable from the stack/heap vector without GcRoot overhead.
    std::vector<void*> window(kWindow, nullptr);

    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < kTotalAllocs; ++i) {
        void* p = nullptr;
        if ((i & 3u) == 0u) {
            p = GC_NEW(ChurnMedObj, i);
        } else {
            p = GC_NEW(ChurnObj, i);
        }
        window[i % kWindow] = p;
        if ((i & 1023u) == 0u) {
            const std::size_t cur = gc.bytes_allocated();
            if (cur > peak_bytes) {
                peak_bytes = cur;
            }
            const std::uint64_t c = gc.cycle_count();
            if (c > last_seen_cycle) {
                const auto st = gc.last_stats();
                stw_samples.push_back(static_cast<double>(st.stw_pause_us));
                reclaimed += st.bytes_reclaimed;
                last_seen_cycle = c;
            }
        }
    }
    const auto t1 = Clock::now();

    window.clear();
    gc.wait_for_collection();
    const std::uint64_t end_cycle = gc.cycle_count();
    const std::uint64_t triggers = gc.auto_trigger_count() - base_triggers;
    const std::size_t end_bytes = gc.bytes_allocated();
    if (end_bytes > peak_bytes) {
        peak_bytes = end_bytes;
    }
    if (end_cycle > last_seen_cycle) {
        const auto st = gc.last_stats();
        stw_samples.push_back(static_cast<double>(st.stw_pause_us));
        reclaimed += st.bytes_reclaimed;
    }

    const double wall_ms = elapsed_ms(t0, t1);
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();

    return AutoSweepResult{
        .label = label,
        .total_ops = kTotalAllocs,
        .wall_ms = wall_ms,
        .ops_per_sec = static_cast<double>(kTotalAllocs) / (wall_ms / 1000.0),
        .peak_heap_mb = static_cast<double>(peak_bytes) / (1024.0 * 1024.0),
        .cycles = triggers,
        .stw_p50_us = percentile(stw_samples, 0.50),
        .stw_max_us = percentile(stw_samples, 1.00),
        .bytes_reclaimed = reclaimed,
    };
}

std::vector<AutoSweepResult> bench_auto_parameter_sweep(gruagach::Collector& gc) {
    std::vector<AutoSweepResult> out;
    auto base = [&]() {
        auto c = make_manual_bench_cfg();
        c.auto_mode = gruagach::AutoCollectMode::Async;
        c.auto_delete_policy = gruagach::AutoDeletePolicy::OnTrigger;
        c.min_heap_bytes = 2 * 1024 * 1024;
        c.heap_growth_percent = 100;
        c.min_gc_interval_ms = 0;
        return c;
    };

    // GOGC growth percent sweep
    for (std::uint32_t g : {25u, 50u, 100u, 200u, 400u}) {
        auto c = base();
        c.heap_growth_percent = g;
        out.push_back(run_auto_sweep_case(gc, "GOGC=" + std::to_string(g) + "%", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    // Min heap floor sweep
    for (std::size_t mh : {512 * 1024ULL, 2 * 1024 * 1024ULL, 8 * 1024 * 1024ULL}) {
        auto c = base();
        c.min_heap_bytes = mh;
        out.push_back(run_auto_sweep_case(gc, "min_heap=" + std::to_string(mh / 1024) + "K", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    // Mode: Sync vs Async
    {
        auto c = base();
        c.auto_mode = gruagach::AutoCollectMode::Sync;
        out.push_back(run_auto_sweep_case(gc, "mode=Sync (GOGC=100)", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    // Delete policy sweep
    {
        auto c = base();
        c.auto_delete_policy = gruagach::AutoDeletePolicy::BoundedOnTrigger;
        c.max_deletes_per_trigger = 64;
        out.push_back(run_auto_sweep_case(gc, "del=Bounded(64)", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    {
        auto c = base();
        c.auto_delete_policy = gruagach::AutoDeletePolicy::BoundedOnTrigger;
        c.max_deletes_per_trigger = 256;
        out.push_back(run_auto_sweep_case(gc, "del=Bounded(256)", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    {
        auto c = base();
        c.auto_delete_policy = gruagach::AutoDeletePolicy::Explicit;
        out.push_back(run_auto_sweep_case(gc, "del=Explicit", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    // Soft memory limit sweep
    {
        auto c = base();
        c.soft_memory_limit_bytes = 4 * 1024 * 1024;
        c.soft_limit_trigger_percent = 85;
        out.push_back(run_auto_sweep_case(gc, "soft=4M(85%)", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    {
        auto c = base();
        c.soft_memory_limit_bytes = 2 * 1024 * 1024;
        c.soft_limit_trigger_percent = 75;
        out.push_back(run_auto_sweep_case(gc, "soft=2M(75%)", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    // Cooldown interval sweep (with runaway-burst 2x override active)
    for (std::uint32_t cd : {0u, 2u, 5u, 25u}) {
        auto c = base();
        c.min_gc_interval_ms = cd;
        out.push_back(run_auto_sweep_case(gc, "cooldown=" + std::to_string(cd) + "ms", c, false,
                                          gruagach::MemoryPressureLevel::Normal));
    }
    // Simulated OS memory pressure sweep
    out.push_back(run_auto_sweep_case(gc, "pressure=Warning", base(), true,
                                      gruagach::MemoryPressureLevel::Warning));
    out.push_back(run_auto_sweep_case(gc, "pressure=Critical", base(), true,
                                      gruagach::MemoryPressureLevel::Critical));
    return out;
}

AutoMtResult bench_auto_mt_churn(gruagach::Collector& gc, int threads) {
    constexpr std::size_t kPerThread = 100'000;
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();

    auto cfg = make_manual_bench_cfg();
    cfg.auto_mode = gruagach::AutoCollectMode::Async;
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::BoundedOnTrigger;
    cfg.max_deletes_per_trigger = 256;
    cfg.min_heap_bytes = 2 * 1024 * 1024;
    cfg.heap_growth_percent = 100;
    cfg.min_gc_interval_ms = 2;
    cfg.enable_os_memory_pressure = true;
    cfg.memory_pressure_poll_ms = 250;
    gc.configure(cfg);

    const std::uint64_t base_triggers = gc.auto_trigger_count();
    std::atomic<std::size_t> peak_bytes{0};
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(threads));
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&gc, &peak_bytes, &ready, &go, t]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
            }
            for (std::size_t i = 0; i < kPerThread; ++i) {
                auto* a = GC_NEW(ChurnObj, static_cast<std::uint64_t>(t * 1000000 + i));
                if ((i & 15u) == 0u) {
                    auto* b = GC_NEW(ChurnObj, i);
                    a->next = b;
                    b->next = a;
                }
                if ((i & 1023u) == 0u) {
                    const std::size_t cur = gc.bytes_allocated();
                    std::size_t prev = peak_bytes.load(std::memory_order_relaxed);
                    while (cur > prev && !peak_bytes.compare_exchange_weak(
                                             prev, cur, std::memory_order_relaxed)) {
                    }
                }
            }
        });
    }

    while (ready.load(std::memory_order_acquire) < threads) {
    }
    const auto t0 = Clock::now();
    go.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }
    const auto t1 = Clock::now();
    gc.wait_for_collection();
    const std::uint64_t triggers = gc.auto_trigger_count() - base_triggers;
    const double wall_ms = elapsed_ms(t0, t1);
    const std::uint64_t total_ops = static_cast<std::uint64_t>(threads) * kPerThread;

    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();

    return AutoMtResult{
        .threads = threads,
        .total_ops = total_ops,
        .wall_ms = wall_ms,
        .ops_per_sec = static_cast<double>(total_ops) / (wall_ms / 1000.0),
        .peak_heap_mb = static_cast<double>(peak_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
        .cycles = triggers,
    };
}

struct HighVmaStwResult {
    std::size_t vma_objects = 0;
    int bg_threads = 0;
    int cycles = 0;
    double suspend_p50_us = 0.0;
    double stw_p50_us = 0.0;
    double stw_p95_us = 0.0;
    double stw_max_us = 0.0;
};

struct OrderedDeleteResult {
    std::size_t chain_len = 0;
    int rounds = 0;
    double delete_p50_ms = 0.0;
    double delete_min_ms = 0.0;
    double delete_max_ms = 0.0;
    std::size_t deleted_objects = 0;
};

struct LeafBuf1M {
    std::byte data[1024 * 1024];
    explicit LeafBuf1M(std::byte v = std::byte{1}) { data[0] = v; }
};

struct LeafHolder {
    GC_MANAGED std::vector<LeafBuf1M*> bufs;
};

struct SmallHolder {
    GC_MANAGED std::vector<SmallObj*> items;
};

struct LargeLeafRssResult {
    std::size_t buf_count = 0;
    std::size_t total_mb = 0;
    int cycles = 0;
    double fork_p50_us = 0.0;
    double stw_p50_us = 0.0;
    double stw_max_us = 0.0;
    double cow_mutate_p50_us = 0.0;
    double dontfork_mb = 0.0;
    std::size_t small_live_objs = 0;
    double small_alloc_ms = 0.0;
    double small_stw_p50_us = 0.0;
    std::size_t slab_chunks_after_small = 0;
};

LargeLeafRssResult bench_large_leaf_rss(gruagach::Collector& gc) {
    constexpr std::size_t kBufCount = 256;
    constexpr int kCycles = 5;
    constexpr std::size_t kPage = 4096;

    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();

    {
        gruagach::GcRoot<LeafHolder> holder(GC_NEW(LeafHolder));
        holder->bufs.reserve(kBufCount);
        for (std::size_t i = 0; i < kBufCount; ++i) {
            auto* b = GC_NEW(LeafBuf1M, std::byte{static_cast<unsigned char>(i & 0xFF)});
            // Touch every 4 KB page so all 256 MB are resident and mapped in page tables.
            for (std::size_t off = 0; off < sizeof(b->data); off += kPage) {
                b->data[off] = static_cast<std::byte>((i + off) & 0xFF);
            }
            holder->bufs.push_back(b);
        }

        // Warmup cycle.
        gc.collect_async();
        gc.wait_for_collection();
        gc.process_deletes();

        std::vector<double> forks;
        std::vector<double> stws;
        std::vector<double> cow_muts;
        forks.reserve(kCycles);
        stws.reserve(kCycles);
        cow_muts.reserve(kCycles);

        for (int c = 0; c < kCycles; ++c) {
            gc.collect_async();
            // Mutate 1,000 pages immediately while forked child is still tracing concurrently!
            const auto m0 = Clock::now();
            for (std::size_t k = 0; k < 1000; ++k) {
                LeafBuf1M* b = holder->bufs[(k * 17 + static_cast<std::size_t>(c)) % kBufCount];
                const std::size_t off = ((k * 37) % (sizeof(b->data) / kPage)) * kPage;
                b->data[off] = static_cast<std::byte>((c + k) & 0xFF);
            }
            const auto m1 = Clock::now();
            cow_muts.push_back(elapsed_us(m0, m1));

            gc.wait_for_collection();
            const auto st = gc.last_stats();
            forks.push_back(static_cast<double>(st.fork_us));
            stws.push_back(static_cast<double>(st.stw_pause_us));
            gc.process_deletes();
        }

        const double dontfork_mb = static_cast<double>(gc.dontfork_bytes()) / (1024.0 * 1024.0);
        gc.wait_for_collection();
        gc.drain_all();

        // [16b] Small-heap adaptive slab scaling (200k x 64B payload -> 128B slots = ~25 MB).
        constexpr std::size_t kSmallLive = 200'000;
        const std::size_t chunks_before = gc.slab_chunk_count();
        gruagach::GcRoot<SmallHolder> sholder(GC_NEW(SmallHolder));
        sholder->items.reserve(kSmallLive);
        const auto s0 = Clock::now();
        for (std::size_t i = 0; i < kSmallLive; ++i) {
            sholder->items.push_back(GC_NEW(SmallObj, i));
        }
        const auto s1 = Clock::now();
        const double small_alloc_ms = elapsed_ms(s0, s1);
        const std::size_t chunks_added = gc.slab_chunk_count() - chunks_before;

        std::vector<double> small_stws;
        for (int c = 0; c < 3; ++c) {
            gc.collect_async();
            gc.wait_for_collection();
            small_stws.push_back(static_cast<double>(gc.last_stats().stw_pause_us));
            gc.process_deletes();
        }

        gc.wait_for_collection();
        gc.drain_all();

        return LargeLeafRssResult{
            .buf_count = kBufCount,
            .total_mb = kBufCount,
            .cycles = kCycles,
            .fork_p50_us = percentile(forks, 0.50),
            .stw_p50_us = percentile(stws, 0.50),
            .stw_max_us = percentile(stws, 1.00),
            .cow_mutate_p50_us = percentile(cow_muts, 0.50),
            .dontfork_mb = dontfork_mb,
            .small_live_objs = kSmallLive,
            .small_alloc_ms = small_alloc_ms,
            .small_stw_p50_us = percentile(small_stws, 0.50),
            .slab_chunks_after_small = chunks_added,
        };
    }
}

HighVmaStwResult bench_high_vma_stw(gruagach::Collector& gc) {
    constexpr std::size_t kLargeCount = 2048;
    constexpr int kBgThreads = 2;
    constexpr int kCycles = 10;

    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();

    std::vector<LargeObj*> large_objs;
    large_objs.reserve(kLargeCount);
    for (std::size_t i = 0; i < kLargeCount; ++i) {
        large_objs.push_back(GC_NEW(LargeObj, std::byte{static_cast<unsigned char>(i & 0xFF)}));
    }

    std::atomic<bool> stop{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> bg;
    bg.reserve(kBgThreads);
    for (int t = 0; t < kBgThreads; ++t) {
        bg.emplace_back([&]() {
            volatile auto* p = GC_NEW(SmallObj, 1);
            (void)p;
            ready.fetch_add(1, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < kBgThreads) {
        std::this_thread::yield();
    }

    // Warmup cycle.
    gc.collect_async();
    gc.wait_for_collection();
    gc.process_deletes();

    std::vector<double> suspends;
    std::vector<double> stws;
    suspends.reserve(kCycles);
    stws.reserve(kCycles);
    for (int i = 0; i < kCycles; ++i) {
        gc.collect_async();
        gc.wait_for_collection();
        const auto st = gc.last_stats();
        suspends.push_back(static_cast<double>(st.suspend_us));
        stws.push_back(static_cast<double>(st.stw_pause_us));
        gc.process_deletes();
    }

    stop.store(true, std::memory_order_release);
    for (auto& th : bg) {
        th.join();
    }
    do_not_optimize(large_objs.data());
    large_objs.clear();
    gc.wait_for_collection();
    gc.drain_all();

    return HighVmaStwResult{
        .vma_objects = kLargeCount,
        .bg_threads = kBgThreads,
        .cycles = kCycles,
        .suspend_p50_us = percentile(suspends, 0.50),
        .stw_p50_us = percentile(stws, 0.50),
        .stw_p95_us = percentile(stws, 0.95),
        .stw_max_us = percentile(stws, 1.00),
    };
}

[[gnu::noinline]] void make_dead_link_chain(std::size_t n) {
    LinkNode* head = nullptr;
    for (std::size_t i = 0; i < n; ++i) {
        auto* node = GC_NEW(LinkNode);
        node->next = head;
        head = node;
    }
    do_not_optimize(head);
}

[[gnu::noinline]] void bench_scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
#if defined(__aarch64__)
    asm volatile(
        "mov x1, xzr\nmov x2, xzr\nmov x3, xzr\nmov x4, xzr\n"
        "mov x5, xzr\nmov x6, xzr\nmov x7, xzr\nmov x8, xzr\n"
        "mov x9, xzr\nmov x10, xzr\nmov x11, xzr\nmov x12, xzr\n"
        "mov x13, xzr\nmov x14, xzr\nmov x15, xzr\nmov x16, xzr\n"
        "mov x17, xzr\n"
        : : : "x1","x2","x3","x4","x5","x6","x7","x8","x9",
              "x10","x11","x12","x13","x14","x15","x16","x17","memory");
#endif
}

OrderedDeleteResult bench_ordered_delete_dispatch(gruagach::Collector& gc) {
    constexpr std::size_t kChainLen = 20'000;
    constexpr int kRounds = 3;

    auto cfg = make_manual_bench_cfg();
    cfg.ordered_destruction = true;
    gc.configure(cfg);
    gc.wait_for_collection();
    gc.drain_all();

    std::vector<double> del_ms;
    del_ms.reserve(kRounds);
    std::size_t last_deleted = 0;

    for (int r = 0; r < kRounds; ++r) {
        make_dead_link_chain(kChainLen);
        bench_scrub_stack();
        gc.collect_async();
        gc.wait_for_collection();

        const auto t0 = Clock::now();
        const std::size_t del = gc.process_deletes();
        const auto t1 = Clock::now();
        del_ms.push_back(elapsed_ms(t0, t1));
        last_deleted = del;
        gc.drain_all();
    }

    return OrderedDeleteResult{
        .chain_len = kChainLen,
        .rounds = kRounds,
        .delete_p50_ms = percentile(del_ms, 0.50),
        .delete_min_ms = percentile(del_ms, 0.00),
        .delete_max_ms = percentile(del_ms, 1.00),
        .deleted_objects = last_deleted,
    };
}

struct GenerationalBenchResult {
    std::size_t old_live = 0;
    std::size_t young_churn = 0;
    int rounds = 0;
    double major_stw_p50_us = 0.0;
    double major_trace_p50_us = 0.0;
    double major_total_p50_us = 0.0;
    double minor_stw_p50_us = 0.0;
    double minor_trace_p50_us = 0.0;
    double minor_total_p50_us = 0.0;
    double trace_speedup = 0.0;
    double total_speedup = 0.0;
};

GenerationalBenchResult bench_generational_minor_vs_major(gruagach::Collector& gc) {
    constexpr std::size_t kOldLive = 200'000;
    constexpr std::size_t kYoungChurn = 5'000;
    constexpr int kRounds = 5;

    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    gc.configure(make_manual_bench_cfg());
    gc.wait_for_collection();
    gc.drain_all();

    gruagach::GcRoot<LinkNode> old_head(nullptr);
    for (std::size_t i = 0; i < kOldLive; ++i) {
        auto* n = GC_NEW(LinkNode);
        n->next = old_head.get();
        old_head = n;
    }

    // Warmup + promote all 200k LinkNodes into Old generation.
    scrub_stack();
    (void)gc.collect();

    std::vector<double> maj_stw, maj_trace, maj_total;
    std::vector<double> min_stw, min_trace, min_total;

    for (int r = 0; r < kRounds; ++r) {
        // Re-promote after each round so Minor GC always runs cleanly with 200k Old.
        for (std::size_t i = 0; i < kYoungChurn; ++i) {
            volatile auto* trash = GC_NEW(LinkNode);
            (void)trash;
        }
        bench_scrub_stack();
        const auto m_st = gc.collect_minor();
        min_stw.push_back(static_cast<double>(m_st.stw_pause_us));
        min_trace.push_back(static_cast<double>(m_st.trace_time_us));
        min_total.push_back(static_cast<double>(m_st.total_time_us));

        for (std::size_t i = 0; i < kYoungChurn; ++i) {
            volatile auto* trash = GC_NEW(LinkNode);
            (void)trash;
        }
        bench_scrub_stack();
        const auto f_st = gc.collect();
        maj_stw.push_back(static_cast<double>(f_st.stw_pause_us));
        maj_trace.push_back(static_cast<double>(f_st.trace_time_us));
        maj_total.push_back(static_cast<double>(f_st.total_time_us));
    }

    old_head = nullptr;
    gc.drain_all();

    const double maj_tr = percentile(maj_trace, 0.50);
    const double min_tr = percentile(min_trace, 0.50);
    const double maj_tot = percentile(maj_total, 0.50);
    const double min_tot = percentile(min_total, 0.50);
    return GenerationalBenchResult{
        .old_live = kOldLive,
        .young_churn = kYoungChurn,
        .rounds = kRounds,
        .major_stw_p50_us = percentile(maj_stw, 0.50),
        .major_trace_p50_us = maj_tr,
        .major_total_p50_us = maj_tot,
        .minor_stw_p50_us = percentile(min_stw, 0.50),
        .minor_trace_p50_us = min_tr,
        .minor_total_p50_us = min_tot,
        .trace_speedup = min_tr > 0.0 ? (maj_tr / min_tr) : 0.0,
        .total_speedup = min_tot > 0.0 ? (maj_tot / min_tot) : 0.0,
    };
}

void write_json(const std::string& path,
                const std::vector<AllocResult>& small_alloc,
                const std::vector<AllocResult>& large_alloc,
                const StackBenchResult& stack1,
                const StackBenchResult& stack4,
                const std::vector<HeapScaleResult>& heap_scale,
                const SyncVsAsyncResult& sync_async,
                const std::vector<MtScaleResult>& mt_scale,
                const CyclicResult& cyclic,
                const std::vector<StackRealisticResult>& stack_realistic,
                const std::vector<TlabBurstResult>& tlab_burst,
                const MixedWorkloadResult& mixed,
                const std::vector<AutoFastPathResult>& auto_fp,
                const std::vector<AutoSweepResult>& auto_sweep,
                const AutoMtResult& auto_mt,
                const HighVmaStwResult& high_vma,
                const OrderedDeleteResult& ord_del,
                const LargeLeafRssResult& leaf_rss,
                const GenerationalBenchResult& gen_res) {
    std::ofstream out(path);
    if (!out) {
        std::fprintf(stderr, "ERROR: Failed to open JSON output path: %s\n", path.c_str());
        std::exit(1);
    }

    out << "{\n";
    out << "  \"meta\": {\n";
    out << "    \"os\": \"" << detect_os() << "\",\n";
    out << "    \"arch\": \"" << detect_arch() << "\",\n";
    out << "    \"compiler\": \"" << detect_compiler() << "\",\n";
    out << "    \"build_mode\": \"" << detect_build_mode() << "\",\n";
    out << "    \"hw_threads\": " << std::thread::hardware_concurrency() << "\n";
    out << "  },\n";

    auto emit_alloc = [&](const AllocResult& r, bool comma) {
        out << "    {\"label\": \"" << r.label << "\", \"objects\": " << r.objects
            << ", \"alloc_ms\": " << r.alloc_ms
            << ", \"alloc_ops_per_sec\": " << r.alloc_ops_per_sec
            << ", \"alloc_ns_per_op\": " << r.alloc_ns_per_op
            << ", \"free_ms\": " << r.free_ms
            << ", \"free_ops_per_sec\": " << r.free_ops_per_sec
            << ", \"free_ns_per_op\": " << r.free_ns_per_op
            << ", \"total_ms\": " << r.total_ms
            << ", \"total_ops_per_sec\": " << r.total_ops_per_sec
            << ", \"total_ns_per_op\": " << r.total_ns_per_op
            << ", \"stw_us\": " << r.stw_us
            << ", \"delete_dispatch_ms\": " << r.delete_dispatch_ms << "}"
            << (comma ? "," : "") << "\n";
    };

    out << "  \"alloc_small\": [\n";
    for (std::size_t i = 0; i < small_alloc.size(); ++i) {
        emit_alloc(small_alloc[i], i + 1 < small_alloc.size());
    }
    out << "  ],\n";

    out << "  \"alloc_large\": [\n";
    for (std::size_t i = 0; i < large_alloc.size(); ++i) {
        emit_alloc(large_alloc[i], i + 1 < large_alloc.size());
    }
    out << "  ],\n";

    auto emit_stack = [&](const StackBenchResult& s, bool comma) {
        out << "    {\"threads\": " << s.threads
            << ", \"total_ops\": " << s.total_ops
            << ", \"treiber_ops_per_sec\": " << s.treiber_ops_per_sec
            << ", \"mutex_ops_per_sec\": " << s.mutex_ops_per_sec
            << ", \"treiber_ns_per_op\": " << s.treiber_ns_per_op
            << ", \"mutex_ns_per_op\": " << s.mutex_ns_per_op
            << ", \"speedup\": " << s.speedup << "}"
            << (comma ? "," : "") << "\n";
    };
    out << "  \"stack_contention\": [\n";
    emit_stack(stack1, true);
    emit_stack(stack4, false);
    out << "  ],\n";

    out << "  \"heap_scaling\": [\n";
    for (std::size_t i = 0; i < heap_scale.size(); ++i) {
        const auto& r = heap_scale[i];
        out << "    {\"live_objects\": " << r.live_objects
            << ", \"stw_p50_us\": " << r.stw_p50_us
            << ", \"stw_p95_us\": " << r.stw_p95_us
            << ", \"stw_max_us\": " << r.stw_max_us
            << ", \"total_p50_us\": " << r.total_p50_us
            << ", \"total_p95_us\": " << r.total_p95_us
            << ", \"trace_objs_per_sec\": " << r.trace_objs_per_sec << "}"
            << (i + 1 < heap_scale.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"sync_vs_async\": {\n";
    out << "    \"live_objects\": " << sync_async.live_objects << ",\n";
    out << "    \"cycles\": " << sync_async.cycles << ",\n";
    out << "    \"sync_wall_ms\": " << sync_async.sync_wall_ms << ",\n";
    out << "    \"async_wall_ms\": " << sync_async.async_wall_ms << ",\n";
    out << "    \"sync_mutator_iters_per_sec\": " << sync_async.sync_mutator_iters_per_sec << ",\n";
    out << "    \"async_mutator_iters_per_sec\": " << sync_async.async_mutator_iters_per_sec << ",\n";
    out << "    \"sync_pause_p50_us\": " << sync_async.sync_pause_p50_us << ",\n";
    out << "    \"async_stw_p50_us\": " << sync_async.async_stw_p50_us << "\n";
    out << "  },\n";

    out << "  \"mt_scaling\": [\n";
    for (std::size_t i = 0; i < mt_scale.size(); ++i) {
        const auto& r = mt_scale[i];
        out << "    {\"threads\": " << r.threads
            << ", \"alloc_ops_per_sec\": " << r.alloc_ops_per_sec
            << ", \"stw_p50_us\": " << r.stw_p50_us
            << ", \"stw_max_us\": " << r.stw_max_us
            << ", \"collected_objects\": " << r.collected_objects << "}"
            << (i + 1 < mt_scale.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"cyclic_reclamation\": {\n";
    out << "    \"nodes\": " << cyclic.nodes << ",\n";
    out << "    \"alloc_ms\": " << cyclic.alloc_ms << ",\n";
    out << "    \"alloc_objs_per_sec\": " << cyclic.alloc_objs_per_sec << ",\n";
    out << "    \"free_ms\": " << cyclic.free_ms << ",\n";
    out << "    \"free_objs_per_sec\": " << cyclic.free_objs_per_sec << ",\n";
    out << "    \"stw_p50_us\": " << cyclic.stw_p50_us << ",\n";
    out << "    \"delete_dispatch_ms\": " << cyclic.delete_dispatch_ms << ",\n";
    out << "    \"total_ms\": " << cyclic.total_ms << ",\n";
    out << "    \"bytes_reclaimed\": " << cyclic.bytes_reclaimed << "\n";
    out << "  },\n";

    out << "  \"stack_realistic\": [\n";
    for (std::size_t i = 0; i < stack_realistic.size(); ++i) {
        const auto& r = stack_realistic[i];
        out << "    {\"threads\": " << r.threads
            << ", \"treiber_ops_per_sec\": " << r.treiber_ops_per_sec
            << ", \"mutex_ops_per_sec\": " << r.mutex_ops_per_sec
            << ", \"treiber_p99_ns\": " << r.treiber_p99_ns
            << ", \"mutex_p99_ns\": " << r.mutex_p99_ns
            << ", \"treiber_fairness\": " << r.treiber_fairness
            << ", \"mutex_fairness\": " << r.mutex_fairness
            << ", \"speedup\": " << r.speedup << "}"
            << (i + 1 < stack_realistic.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"tlab_mt_alloc_burst\": [\n";
    for (std::size_t i = 0; i < tlab_burst.size(); ++i) {
        const auto& r = tlab_burst[i];
        out << "    {\"threads\": " << r.threads
            << ", \"total_objects\": " << r.total_objects
            << ", \"gc_alloc_ms\": " << r.gc_alloc_ms
            << ", \"gc_alloc_ops_per_sec\": " << r.gc_alloc_ops_per_sec
            << ", \"gc_alloc_ns_per_op\": " << r.gc_alloc_ns_per_op
            << ", \"gc_free_ms\": " << r.gc_free_ms
            << ", \"gc_free_ops_per_sec\": " << r.gc_free_ops_per_sec
            << ", \"gc_free_ns_per_op\": " << r.gc_free_ns_per_op
            << ", \"gc_stw_us\": " << r.gc_stw_us
            << ", \"gc_delete_ms\": " << r.gc_delete_ms
            << ", \"raw_alloc_ms\": " << r.raw_alloc_ms
            << ", \"raw_alloc_ops_per_sec\": " << r.raw_alloc_ops_per_sec
            << ", \"raw_alloc_ns_per_op\": " << r.raw_alloc_ns_per_op
            << ", \"raw_free_ms\": " << r.raw_free_ms
            << ", \"raw_free_ops_per_sec\": " << r.raw_free_ops_per_sec
            << ", \"raw_free_ns_per_op\": " << r.raw_free_ns_per_op
            << ", \"shared_alloc_ms\": " << r.shared_alloc_ms
            << ", \"shared_alloc_ops_per_sec\": " << r.shared_alloc_ops_per_sec
            << ", \"shared_alloc_ns_per_op\": " << r.shared_alloc_ns_per_op
            << ", \"shared_free_ms\": " << r.shared_free_ms
            << ", \"shared_free_ops_per_sec\": " << r.shared_free_ops_per_sec
            << ", \"shared_free_ns_per_op\": " << r.shared_free_ns_per_op
            << ", \"gc_alloc_scaling_vs_1t\": " << r.gc_alloc_scaling_vs_1t << "}"
            << (i + 1 < tlab_burst.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"mixed_size_workload\": {\n";
    out << "    \"total_objects\": " << mixed.total_objects << ",\n";
    out << "    \"alloc_ms\": " << mixed.alloc_ms << ",\n";
    out << "    \"alloc_ops_per_sec\": " << mixed.alloc_ops_per_sec << ",\n";
    out << "    \"free_ms\": " << mixed.free_ms << ",\n";
    out << "    \"free_ops_per_sec\": " << mixed.free_ops_per_sec << ",\n";
    out << "    \"delete_dispatch_ms\": " << mixed.delete_dispatch_ms << ",\n";
    out << "    \"total_ms\": " << mixed.total_ms << ",\n";
    out << "    \"stw_p50_us\": " << mixed.stw_p50_us << ",\n";
    out << "    \"bytes_reclaimed\": " << mixed.bytes_reclaimed << "\n";
    out << "  },\n";

    out << "  \"auto_fast_path\": [\n";
    for (std::size_t i = 0; i < auto_fp.size(); ++i) {
        const auto& r = auto_fp[i];
        out << "    {\"label\": \"" << r.label
            << "\", \"ns_per_op\": " << r.ns_per_op
            << ", \"ops_per_sec\": " << r.ops_per_sec << "}"
            << (i + 1 < auto_fp.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"auto_parameter_sweep\": [\n";
    for (std::size_t i = 0; i < auto_sweep.size(); ++i) {
        const auto& r = auto_sweep[i];
        out << "    {\"label\": \"" << r.label
            << "\", \"total_ops\": " << r.total_ops
            << ", \"wall_ms\": " << r.wall_ms
            << ", \"ops_per_sec\": " << r.ops_per_sec
            << ", \"peak_heap_mb\": " << r.peak_heap_mb
            << ", \"cycles\": " << r.cycles
            << ", \"stw_p50_us\": " << r.stw_p50_us
            << ", \"stw_max_us\": " << r.stw_max_us
            << ", \"bytes_reclaimed\": " << r.bytes_reclaimed << "}"
            << (i + 1 < auto_sweep.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"auto_mt_churn\": {\n";
    out << "    \"threads\": " << auto_mt.threads << ",\n";
    out << "    \"total_ops\": " << auto_mt.total_ops << ",\n";
    out << "    \"wall_ms\": " << auto_mt.wall_ms << ",\n";
    out << "    \"ops_per_sec\": " << auto_mt.ops_per_sec << ",\n";
    out << "    \"peak_heap_mb\": " << auto_mt.peak_heap_mb << ",\n";
    out << "    \"cycles\": " << auto_mt.cycles << "\n";
    out << "  },\n";

    out << "  \"high_vma_stw\": {\n";
    out << "    \"vma_objects\": " << high_vma.vma_objects << ",\n";
    out << "    \"bg_threads\": " << high_vma.bg_threads << ",\n";
    out << "    \"cycles\": " << high_vma.cycles << ",\n";
    out << "    \"suspend_p50_us\": " << high_vma.suspend_p50_us << ",\n";
    out << "    \"stw_p50_us\": " << high_vma.stw_p50_us << ",\n";
    out << "    \"stw_p95_us\": " << high_vma.stw_p95_us << ",\n";
    out << "    \"stw_max_us\": " << high_vma.stw_max_us << "\n";
    out << "  },\n";

    out << "  \"ordered_delete_dispatch\": {\n";
    out << "    \"chain_len\": " << ord_del.chain_len << ",\n";
    out << "    \"rounds\": " << ord_del.rounds << ",\n";
    out << "    \"delete_p50_ms\": " << ord_del.delete_p50_ms << ",\n";
    out << "    \"delete_min_ms\": " << ord_del.delete_min_ms << ",\n";
    out << "    \"delete_max_ms\": " << ord_del.delete_max_ms << ",\n";
    out << "    \"deleted_objects\": " << ord_del.deleted_objects << "\n";
    out << "  },\n";

    out << "  \"large_leaf_rss\": {\n";
    out << "    \"buf_count\": " << leaf_rss.buf_count << ",\n";
    out << "    \"total_mb\": " << leaf_rss.total_mb << ",\n";
    out << "    \"cycles\": " << leaf_rss.cycles << ",\n";
    out << "    \"fork_p50_us\": " << leaf_rss.fork_p50_us << ",\n";
    out << "    \"stw_p50_us\": " << leaf_rss.stw_p50_us << ",\n";
    out << "    \"stw_max_us\": " << leaf_rss.stw_max_us << ",\n";
    out << "    \"cow_mutate_p50_us\": " << leaf_rss.cow_mutate_p50_us << ",\n";
    out << "    \"dontfork_mb\": " << leaf_rss.dontfork_mb << ",\n";
    out << "    \"small_live_objs\": " << leaf_rss.small_live_objs << ",\n";
    out << "    \"small_alloc_ms\": " << leaf_rss.small_alloc_ms << ",\n";
    out << "    \"small_stw_p50_us\": " << leaf_rss.small_stw_p50_us << ",\n";
    out << "    \"slab_chunks_after_small\": " << leaf_rss.slab_chunks_after_small << "\n";
    out << "  },\n";

    out << "  \"generational_minor_vs_major\": {\n";
    out << "    \"old_live\": " << gen_res.old_live << ",\n";
    out << "    \"young_churn\": " << gen_res.young_churn << ",\n";
    out << "    \"rounds\": " << gen_res.rounds << ",\n";
    out << "    \"major_stw_p50_us\": " << gen_res.major_stw_p50_us << ",\n";
    out << "    \"major_trace_p50_us\": " << gen_res.major_trace_p50_us << ",\n";
    out << "    \"major_total_p50_us\": " << gen_res.major_total_p50_us << ",\n";
    out << "    \"minor_stw_p50_us\": " << gen_res.minor_stw_p50_us << ",\n";
    out << "    \"minor_trace_p50_us\": " << gen_res.minor_trace_p50_us << ",\n";
    out << "    \"minor_total_p50_us\": " << gen_res.minor_total_p50_us << ",\n";
    out << "    \"trace_speedup\": " << gen_res.trace_speedup << ",\n";
    out << "    \"total_speedup\": " << gen_res.total_speedup << "\n";
    out << "  }\n";
    out << "}\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string json_path;
    bool only_stage12 = false;
    bool only_stage3 = false;
    bool only_stage4 = false;
    bool only_stage5 = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_path = argv[++i];
        } else if (std::strcmp(argv[i], "--only-stage12") == 0) {
            only_stage12 = true;
        } else if (std::strcmp(argv[i], "--only-stage3") == 0) {
            only_stage3 = true;
        } else if (std::strcmp(argv[i], "--only-stage4") == 0) {
            only_stage4 = true;
        } else if (std::strcmp(argv[i], "--only-stage5") == 0) {
            only_stage5 = true;
        }
    }

    std::printf("=== Gruagach Benchmark Suite (%s %s, %s, %s, %u threads) ===\n",
                detect_os().c_str(), detect_arch().c_str(),
                detect_compiler().c_str(), detect_build_mode().c_str(),
                std::thread::hardware_concurrency());

    auto& gc = gruagach::Collector::instance();

    if (only_stage5) {
        const auto auto_fp = bench_auto_fast_path(gc);
        std::printf("\n[11] Auto-GC Fast-Path Overhead (50,000 x 64B, median of 5):\n");
        for (const auto& r : auto_fp) {
            std::printf("  %-24s %6.2f ns/op (%10.0f ops/s)\n",
                        r.label.c_str(), r.ns_per_op, r.ops_per_sec);
        }

        const auto gen_res = bench_generational_minor_vs_major(gc);
        std::printf("\n[17] BiBOP Full Trace vs Generational Minor GC (%zu Old LinkNodes + %zu Young churn, %d rounds):\n",
                    gen_res.old_live, gen_res.young_churn, gen_res.rounds);
        std::printf("  Major: STW p50=%6.1f us | trace p50=%7.1f us | total p50=%7.1f us\n",
                    gen_res.major_stw_p50_us, gen_res.major_trace_p50_us, gen_res.major_total_p50_us);
        std::printf("  Minor: STW p50=%6.1f us | trace p50=%7.1f us | total p50=%7.1f us | speedup: trace=%.2fx total=%.2fx\n",
                    gen_res.minor_stw_p50_us, gen_res.minor_trace_p50_us, gen_res.minor_total_p50_us,
                    gen_res.trace_speedup, gen_res.total_speedup);
        return 0;
    }

    if (only_stage4) {
        const auto heap_scale = bench_heap_scaling(gc);
        std::printf("\n[4] Forked/Concurrent GC Heap Scaling (linked list):\n");
        for (const auto& r : heap_scale) {
            std::printf("  %6zu live | STW p50=%6.1f us p95=%6.1f us max=%6.1f us | Total p50=%8.1f us | %10.0f obj/s\n",
                        r.live_objects, r.stw_p50_us, r.stw_p95_us, r.stw_max_us,
                        r.total_p50_us, r.trace_objs_per_sec);
        }

        const auto sync_async = bench_sync_vs_async(gc);
        std::printf("\n[5] Sync vs Async Collect (50,000 live, 10 cycles + mutator work):\n");
        std::printf("  Sync : wall=%7.2f ms | mutator=%5.2f it/s | blocking pause p50=%7.1f us\n",
                    sync_async.sync_wall_ms, sync_async.sync_mutator_iters_per_sec, sync_async.sync_pause_p50_us);
        std::printf("  Async: wall=%7.2f ms | mutator=%5.2f it/s | STW pause p50     =%7.1f us\n",
                    sync_async.async_wall_ms, sync_async.async_mutator_iters_per_sec, sync_async.async_stw_p50_us);

        const auto auto_fp = bench_auto_fast_path(gc);
        std::printf("\n[11] Auto-GC Fast-Path Overhead (50,000 x 64B, median of 5):\n");
        for (const auto& r : auto_fp) {
            std::printf("  %-24s %6.2f ns/op (%10.0f ops/s)\n",
                        r.label.c_str(), r.ns_per_op, r.ops_per_sec);
        }

        const auto s3 = bench_large_leaf_rss(gc);
        std::printf("\n[16] Large Resident Leaf Working Set (%zu x 1MB = %zu MB dirty, %d cycles):\n",
                    s3.buf_count, s3.total_mb, s3.cycles);
        std::printf("  fork p50=%6.1f us | STW p50=%6.1f us max=%6.1f us | post-fork CoW mutate (1K pages) p50=%7.1f us | dontfork=%.1f MB\n",
                    s3.fork_p50_us, s3.stw_p50_us, s3.stw_max_us, s3.cow_mutate_p50_us, s3.dontfork_mb);
        std::printf("  [16b] %zu x 128B live: alloc=%6.2f ms | STW p50=%6.1f us | new_slabs=%zu\n",
                    s3.small_live_objs, s3.small_alloc_ms, s3.small_stw_p50_us, s3.slab_chunks_after_small);
        return 0;
    }

    if (only_stage3) {
        const auto s3 = bench_large_leaf_rss(gc);
        std::printf("\n[16] Large Resident Leaf Working Set (%zu x 1MB = %zu MB dirty, %d cycles):\n",
                    s3.buf_count, s3.total_mb, s3.cycles);
        std::printf("  fork p50=%6.1f us | STW p50=%6.1f us max=%6.1f us | post-fork CoW mutate (1K pages) p50=%7.1f us | dontfork=%.1f MB\n",
                    s3.fork_p50_us, s3.stw_p50_us, s3.stw_max_us, s3.cow_mutate_p50_us, s3.dontfork_mb);
        std::printf("  [16b] %zu x 128B live: alloc=%6.2f ms | STW p50=%6.1f us | new_slabs=%zu\n",
                    s3.small_live_objs, s3.small_alloc_ms, s3.small_stw_p50_us, s3.slab_chunks_after_small);
        return 0;
    }

    if (only_stage12) {
        const auto high_vma = bench_high_vma_stw(gc);
        std::printf("\n[14] High-VMA STW Latency (%zu x 32KB large VMAs, %d bg threads, %d cycles):\n",
                    high_vma.vma_objects, high_vma.bg_threads, high_vma.cycles);
        std::printf("  suspend p50=%6.1f us | STW p50=%6.1f us p95=%6.1f us max=%6.1f us\n",
                    high_vma.suspend_p50_us, high_vma.stw_p50_us,
                    high_vma.stw_p95_us, high_vma.stw_max_us);

        const auto ord_del = bench_ordered_delete_dispatch(gc);
        std::printf("\n[15] Main-Thread Ordered Delete Dispatch (%zu-node LinkNode chain, %d rounds):\n",
                    ord_del.chain_len, ord_del.rounds);
        std::printf("  process_deletes() p50=%6.3f ms (min=%6.3f ms max=%6.3f ms) | deleted=%zu\n",
                    ord_del.delete_p50_ms, ord_del.delete_min_ms,
                    ord_del.delete_max_ms, ord_del.deleted_objects);
        return 0;
    }

    const auto small_alloc = bench_alloc_small(gc);
    std::printf("\n[1] Small Allocation (50,000 x 64B, Alloc vs Free/Async Reclaim):\n");
    for (const auto& r : small_alloc) {
        std::printf("  %-22s alloc=%6.1f ns (%10.0f/s) | free=%6.1f ns (%5.2f ms, stw=%5.1f us, del=%4.2f ms) | total=%6.1f ns\n",
                    r.label.c_str(), r.alloc_ns_per_op, r.alloc_ops_per_sec,
                    r.free_ns_per_op, r.free_ms, r.stw_us, r.delete_dispatch_ms, r.total_ns_per_op);
    }

    const auto large_alloc = bench_alloc_large(gc);
    std::printf("\n[2] Large Allocation (256 x 32KB, Alloc vs Free/Async Reclaim):\n");
    for (const auto& r : large_alloc) {
        std::printf("  %-22s alloc=%5.2f ms (%9.0f/s) | free=%5.2f ms (stw=%5.1f us, del=%4.2f ms) | total=%5.2f ms\n",
                    r.label.c_str(), r.alloc_ms, r.alloc_ops_per_sec,
                    r.free_ms, r.stw_us, r.delete_dispatch_ms, r.total_ms);
    }

    const auto stack1 = bench_stack_contention(1);
    const auto stack4 = bench_stack_contention(4);
    std::printf("\n[3] TreiberStack vs MutexStack:\n");
    for (const auto* s : {&stack1, &stack4}) {
        std::printf("  %dT: Treiber %10.0f ops/s (%5.1f ns) | Mutex %10.0f ops/s (%5.1f ns) | speedup %.2fx\n",
                    s->threads, s->treiber_ops_per_sec, s->treiber_ns_per_op,
                    s->mutex_ops_per_sec, s->mutex_ns_per_op, s->speedup);
    }

    const auto heap_scale = bench_heap_scaling(gc);
    std::printf("\n[4] Forked GC Heap Scaling (linked list):\n");
    for (const auto& r : heap_scale) {
        std::printf("  %6zu live | STW p50=%6.1f us p95=%6.1f us max=%6.1f us | Total p50=%8.1f us | %10.0f obj/s\n",
                    r.live_objects, r.stw_p50_us, r.stw_p95_us, r.stw_max_us,
                    r.total_p50_us, r.trace_objs_per_sec);
    }

    const auto sync_async = bench_sync_vs_async(gc);
    std::printf("\n[5] Sync vs Async Collect (50,000 live, 10 cycles + mutator work):\n");
    std::printf("  Sync : wall=%7.2f ms | mutator=%5.2f it/s | blocking pause p50=%7.1f us\n",
                sync_async.sync_wall_ms, sync_async.sync_mutator_iters_per_sec, sync_async.sync_pause_p50_us);
    std::printf("  Async: wall=%7.2f ms | mutator=%5.2f it/s | STW pause p50     =%7.1f us\n",
                sync_async.async_wall_ms, sync_async.async_mutator_iters_per_sec, sync_async.async_stw_p50_us);

    std::vector<MtScaleResult> mt_scale;
    std::printf("\n[6] Multithreaded GC Scaling:\n");
    for (int nt : {1, 2, 4, 8}) {
        auto r = bench_multithreaded(gc, nt);
        std::printf("  %dT: alloc=%10.0f ops/s | STW p50=%6.1f us max=%6.1f us | collected=%zu\n",
                    r.threads, r.alloc_ops_per_sec, r.stw_p50_us, r.stw_max_us, r.collected_objects);
        mt_scale.push_back(r);
    }

    const auto cyclic = bench_cyclic_reclamation(gc);
    std::printf("\n[7] Cyclic Graph Reclamation (10,000 nodes x 3 vector edges):\n");
    std::printf("  alloc=%5.2f ms (%10.0f obj/s) | free=%5.2f ms (%10.0f obj/s, stw=%5.1f us, del=%4.2f ms) | total=%5.2f ms | reclaimed=%zu bytes\n",
                cyclic.alloc_ms, cyclic.alloc_objs_per_sec,
                cyclic.free_ms, cyclic.free_objs_per_sec,
                cyclic.stw_p50_us, cyclic.delete_dispatch_ms,
                cyclic.total_ms, cyclic.bytes_reclaimed);

    std::vector<StackRealisticResult> stack_realistic;
    std::printf("\n[8] TreiberStack vs MutexStack (realistic ~100ns work + fairness):\n");
    for (int nt : {1, 4}) {
        auto r = bench_stack_realistic(nt);
        std::printf("  %dT: Treiber %10.0f ops/s p99=%6.1f ns fair=%.2f | Mutex %10.0f ops/s p99=%6.1f ns fair=%.2f | %.2fx\n",
                    r.threads, r.treiber_ops_per_sec, r.treiber_p99_ns, r.treiber_fairness,
                    r.mutex_ops_per_sec, r.mutex_p99_ns, r.mutex_fairness, r.speedup);
        stack_realistic.push_back(r);
    }

    std::vector<TlabBurstResult> tlab_burst;
    std::printf("\n[9] TLAB Multithreaded Alloc Burst (25,000 x 64B per thread, Alloc vs Free):\n");
    double base_1t_alloc_ops = 0.0;
    for (int nt : {1, 2, 4, 8}) {
        auto r = bench_tlab_mt_burst(gc, nt, base_1t_alloc_ops);
        if (nt == 1) {
            base_1t_alloc_ops = r.gc_alloc_ops_per_sec;
            r.gc_alloc_scaling_vs_1t = 1.0;
        }
        std::printf("  %dT ALLOC: GC %11.0f/s (%5.1f ns, %.2fx) | raw %11.0f/s (%5.1f ns) | shared %11.0f/s (%5.1f ns)\n",
                    r.threads, r.gc_alloc_ops_per_sec, r.gc_alloc_ns_per_op, r.gc_alloc_scaling_vs_1t,
                    r.raw_alloc_ops_per_sec, r.raw_alloc_ns_per_op,
                    r.shared_alloc_ops_per_sec, r.shared_alloc_ns_per_op);
        std::printf("  %dT FREE : GC %5.2f ms (stw=%5.1f us, del=%4.2f ms) | raw %5.2f ms | shared %5.2f ms\n",
                    r.threads, r.gc_free_ms, r.gc_stw_us, r.gc_delete_ms, r.raw_free_ms, r.shared_free_ms);
        tlab_burst.push_back(r);
    }

    const auto mixed = bench_mixed_size_workload(gc);
    std::printf("\n[10] Mixed-Size GC Workload (10,032 objs: 32B..8KB + 32x32KB):\n");
    std::printf("  alloc=%5.2f ms (%10.0f obj/s) | free=%5.2f ms (%10.0f obj/s, stw=%5.1f us, del=%4.2f ms) | total=%5.2f ms | reclaimed=%zu bytes\n",
                mixed.alloc_ms, mixed.alloc_ops_per_sec,
                mixed.free_ms, mixed.free_ops_per_sec,
                mixed.stw_p50_us, mixed.delete_dispatch_ms,
                mixed.total_ms, mixed.bytes_reclaimed);

    const auto auto_fp = bench_auto_fast_path(gc);
    std::printf("\n[11] Auto-GC Fast-Path Overhead (50,000 x 64B, median of 5):\n");
    for (const auto& r : auto_fp) {
        std::printf("  %-24s %6.2f ns/op (%10.0f ops/s)\n",
                    r.label.c_str(), r.ns_per_op, r.ops_per_sec);
    }

    const auto auto_sweep = bench_auto_parameter_sweep(gc);
    std::printf("\n[12] Iterative GC Parameter Sweep (200,000 mixed 64B/384B, 4K sliding window):\n");
    for (const auto& r : auto_sweep) {
        std::printf("  %-22s %6.2f ms | %10.0f/s | peak=%5.2f MB | cycles=%3llu | stw p50=%5.1f us max=%6.1f us | recl=%.1f MB\n",
                    r.label.c_str(), r.wall_ms, r.ops_per_sec, r.peak_heap_mb,
                    static_cast<unsigned long long>(r.cycles),
                    r.stw_p50_us, r.stw_max_us,
                    static_cast<double>(r.bytes_reclaimed) / (1024.0 * 1024.0));
    }

    const auto auto_mt = bench_auto_mt_churn(gc, 4);
    std::printf("\n[13] Multithreaded Auto-GC Churn (4T x 100,000, Async + Bounded(256) + OS Pressure):\n");
    std::printf("  wall=%6.2f ms | %10.0f ops/s | peak=%5.2f MB | cycles=%llu\n",
                auto_mt.wall_ms, auto_mt.ops_per_sec, auto_mt.peak_heap_mb,
                static_cast<unsigned long long>(auto_mt.cycles));

    const auto high_vma = bench_high_vma_stw(gc);
    std::printf("\n[14] High-VMA STW Latency (%zu x 32KB large VMAs, %d bg threads, %d cycles):\n",
                high_vma.vma_objects, high_vma.bg_threads, high_vma.cycles);
    std::printf("  suspend p50=%6.1f us | STW p50=%6.1f us p95=%6.1f us max=%6.1f us\n",
                high_vma.suspend_p50_us, high_vma.stw_p50_us,
                high_vma.stw_p95_us, high_vma.stw_max_us);

    const auto ord_del = bench_ordered_delete_dispatch(gc);
    std::printf("\n[15] Main-Thread Ordered Delete Dispatch (%zu-node LinkNode chain, %d rounds):\n",
                ord_del.chain_len, ord_del.rounds);
    std::printf("  process_deletes() p50=%6.3f ms (min=%6.3f ms max=%6.3f ms) | deleted=%zu\n",
                ord_del.delete_p50_ms, ord_del.delete_min_ms,
                ord_del.delete_max_ms, ord_del.deleted_objects);

    const auto leaf_rss = bench_large_leaf_rss(gc);
    std::printf("\n[16] Large Resident Leaf Working Set (%zu x 1MB = %zu MB dirty, %d cycles):\n",
                leaf_rss.buf_count, leaf_rss.total_mb, leaf_rss.cycles);
    std::printf("  fork p50=%6.1f us | STW p50=%6.1f us max=%6.1f us | post-fork CoW mutate (1K pages) p50=%7.1f us | dontfork=%.1f MB\n",
                leaf_rss.fork_p50_us, leaf_rss.stw_p50_us, leaf_rss.stw_max_us,
                leaf_rss.cow_mutate_p50_us, leaf_rss.dontfork_mb);
    std::printf("  [16b] %zu x 128B live: alloc=%6.2f ms | STW p50=%6.1f us | new_slabs=%zu\n",
                leaf_rss.small_live_objs, leaf_rss.small_alloc_ms,
                leaf_rss.small_stw_p50_us, leaf_rss.slab_chunks_after_small);

    const auto gen_res = bench_generational_minor_vs_major(gc);
    std::printf("\n[17] BiBOP Full Trace vs Generational Minor GC (%zu Old LinkNodes + %zu Young churn, %d rounds):\n",
                gen_res.old_live, gen_res.young_churn, gen_res.rounds);
    std::printf("  Major: STW p50=%6.1f us | trace p50=%7.1f us | total p50=%7.1f us\n",
                gen_res.major_stw_p50_us, gen_res.major_trace_p50_us, gen_res.major_total_p50_us);
    std::printf("  Minor: STW p50=%6.1f us | trace p50=%7.1f us | total p50=%7.1f us | speedup: trace=%.2fx total=%.2fx\n",
                gen_res.minor_stw_p50_us, gen_res.minor_trace_p50_us, gen_res.minor_total_p50_us,
                gen_res.trace_speedup, gen_res.total_speedup);

    if (!json_path.empty()) {
        write_json(json_path, small_alloc, large_alloc, stack1, stack4,
                   heap_scale, sync_async, mt_scale, cyclic,
                   stack_realistic, tlab_burst, mixed,
                   auto_fp, auto_sweep, auto_mt, high_vma, ord_del,
                   leaf_rss, gen_res);
        std::printf("\nWrote benchmark JSON to %s\n", json_path.c_str());
    }
    return 0;
}
