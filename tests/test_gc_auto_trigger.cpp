#include "gruagach/gruagach.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

[[gnu::noinline]]
#if defined(__SANITIZE_ADDRESS__)
[[gnu::no_sanitize_address]]
#endif
void scrub_stack() noexcept {
    volatile std::uint64_t buf[2048];
    for (int i = 0; i < 2048; ++i) {
        buf[i] = 0;
    }
    (void)buf[0];
}

struct GarbageNode {
    std::uint64_t data[12]{};  // 96B payload -> 256B block
    GC_PTR(GarbageNode) next = nullptr;
    explicit GarbageNode(std::uint64_t v = 0) { data[0] = v; }
};

struct CountedNode {
    std::uint64_t pad[8]{};
    GC_PTR(CountedNode) partner = nullptr;
    static inline std::atomic<int> live_count{0};

    CountedNode() { live_count.fetch_add(1, std::memory_order_relaxed); }
    ~CountedNode() { live_count.fetch_sub(1, std::memory_order_relaxed); }
};

struct LargeBlob {
    std::byte buf[32 * 1024]{};
    explicit LargeBlob(std::byte v = std::byte{1}) { buf[0] = v; }
};

struct CaptureSink {
    std::mutex mu;
    std::string text;

    static void callback(const char* line, std::size_t len, void* user_data) noexcept {
        auto* self = static_cast<CaptureSink*>(user_data);
        try {
            std::lock_guard<std::mutex> lock(self->mu);
            self->text.append(line, len);
        } catch (...) {
        }
    }

    std::string snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return text;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        text.clear();
    }
};

gruagach::CollectorConfig base_manual_config() {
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

void reset_collector(gruagach::Collector& gc) {
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    gc.configure(base_manual_config());
    gc.wait_for_collection();
    gc.drain_all();
    gc.flush_logs();
    scrub_stack();
}

[[gnu::noinline]] void alloc_garbage_batch(std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        volatile auto* p = GC_NEW(GarbageNode, i);
        (void)p;
    }
    scrub_stack();
}

[[gnu::noinline]] void alloc_cyclic_garbage(std::size_t pairs) {
    for (std::size_t i = 0; i < pairs; ++i) {
        auto* a = GC_NEW(CountedNode);
        auto* b = GC_NEW(CountedNode);
        a->partner = b;
        b->partner = a;
    }
    scrub_stack();
}

[[gnu::noinline]] void alloc_large_garbage(std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        volatile auto* p = GC_NEW(LargeBlob, std::byte{static_cast<unsigned char>(i & 0xFF)});
        (void)p;
    }
    scrub_stack();
}

[[gnu::noinline]] GarbageNode* build_live_chain(std::size_t count) {
    GarbageNode* head = nullptr;
    for (std::size_t i = 0; i < count; ++i) {
        auto* n = GC_NEW(GarbageNode, i);
        n->next = head;
        head = n;
    }
    return head;
}

[[gnu::noinline]] std::size_t run_growth_sweep_test(gruagach::Collector& gc,
                                                    std::uint32_t growth_pct,
                                                    std::uint64_t& out_triggers,
                                                    std::size_t& out_peak_bytes) {
    reset_collector(gc);

    // Pin ~512 KB of live objects via a single GcRoot linked list.
    constexpr std::size_t kLiveCount = 2000;  // 2000 * 256B = ~512 KB
    gruagach::GcRoot<GarbageNode> head(build_live_chain(kLiveCount));

    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::OnTrigger;
    cfg.min_heap_bytes = 256 * 1024;
    cfg.heap_growth_percent = growth_pct;
    cfg.min_gc_interval_ms = 0;
    gc.configure(cfg);

    // Prime one sync cycle to capture exact live baseline.
    gc.collect();
    const std::size_t next_target = gc.next_auto_trigger_bytes();

    const std::uint64_t base_triggers = gc.auto_trigger_count();
    std::size_t peak = gc.bytes_allocated();

    for (int round = 0; round < 10; ++round) {
        alloc_garbage_batch(1000);  // ~256 KB per round -> ~2.5 MB total churn
        const std::size_t cur = gc.bytes_allocated();
        if (cur > peak) {
            peak = cur;
        }
    }

    out_triggers = gc.auto_trigger_count() - base_triggers;
    out_peak_bytes = peak;
    gc.configure(base_manual_config());
    return next_target;
}

void test_manual_default_no_auto_triggers(gruagach::Collector& gc) {
    reset_collector(gc);
    const std::uint64_t base = gc.auto_trigger_count();
    alloc_garbage_batch(4000);  // ~1 MB
    CHECK(gc.auto_trigger_count() == base);
    CHECK(gc.bytes_allocated() >= 4000 * 256);
    reset_collector(gc);
    std::printf("[PASS] test_manual_default_no_auto_triggers\n");
}

void test_legacy_threshold_shorthand(gruagach::Collector& gc) {
    reset_collector(gc);
    auto cfg = base_manual_config();
    cfg.auto_collect_threshold_bytes = 256 * 1024;
    cfg.min_gc_interval_ms = 0;
    gc.configure(cfg);

    const std::uint64_t base = gc.auto_trigger_count();
    for (int i = 0; i < 6; ++i) {
        alloc_garbage_batch(1000);  // ~256 KB each
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        gc.wait_for_collection();
    }
    gc.wait_for_collection();
    gc.process_deletes();
    CHECK(gc.auto_trigger_count() > base);
    reset_collector(gc);
    std::printf("[PASS] test_legacy_threshold_shorthand\n");
}

void test_gogc_growth_percent_scaling(gruagach::Collector& gc) {
    std::uint64_t trig_50 = 0, trig_200 = 0;
    std::size_t peak_50 = 0, peak_200 = 0;
    const std::size_t next_50 = run_growth_sweep_test(gc, 50, trig_50, peak_50);
    const std::size_t next_200 = run_growth_sweep_test(gc, 200, trig_200, peak_200);

    CHECK(next_200 > next_50);
    CHECK(trig_50 > trig_200);
    CHECK(peak_50 <= peak_200 + 256 * 1024);
    reset_collector(gc);
    std::printf("[PASS] test_gogc_growth_percent_scaling (50%%: next=%zuK trigs=%llu peak=%zuK | 200%%: next=%zuK trigs=%llu peak=%zuK)\n",
                next_50 / 1024, static_cast<unsigned long long>(trig_50), peak_50 / 1024,
                next_200 / 1024, static_cast<unsigned long long>(trig_200), peak_200 / 1024);
}

void test_min_heap_floor(gruagach::Collector& gc) {
    reset_collector(gc);
    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.min_heap_bytes = 2 * 1024 * 1024;
    cfg.heap_growth_percent = 50;
    cfg.min_gc_interval_ms = 0;
    gc.configure(cfg);

    gruagach::GcRoot<GarbageNode> one(GC_NEW(GarbageNode, 42));
    gc.collect();
    CHECK(gc.next_auto_trigger_bytes() == 2 * 1024 * 1024);

    const std::uint64_t base = gc.auto_trigger_count();
    alloc_garbage_batch(500);  // ~128 KB << 2 MB
    CHECK(gc.auto_trigger_count() == base);
    reset_collector(gc);
    std::printf("[PASS] test_min_heap_floor\n");
}

void test_alloc_rate_trigger(gruagach::Collector& gc) {
    reset_collector(gc);
    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.min_heap_bytes = 64 * 1024 * 1024;  // High heap threshold so AllocRate wins
    cfg.alloc_trigger_bytes = 256 * 1024;
    cfg.min_gc_interval_ms = 0;
    gc.configure(cfg);

    const std::uint64_t base = gc.auto_trigger_count();
    alloc_garbage_batch(2500);  // ~640 KB cumulative
    CHECK(gc.auto_trigger_count() > base);
    CHECK(gc.last_stats().trigger_cause == gruagach::GcTriggerCause::AllocRate);
    reset_collector(gc);
    std::printf("[PASS] test_alloc_rate_trigger\n");
}

void test_soft_memory_limit_trigger(gruagach::Collector& gc) {
    reset_collector(gc);
    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.min_heap_bytes = 64 * 1024 * 1024;
    cfg.soft_memory_limit_bytes = 512 * 1024;
    cfg.soft_limit_trigger_percent = 50;  // 256 KB effective soft trigger
    cfg.min_gc_interval_ms = 0;
    gc.configure(cfg);

    CHECK(gc.next_auto_trigger_bytes() == 256 * 1024);
    const std::uint64_t base = gc.auto_trigger_count();
    alloc_large_garbage(10);  // 10 * 32 KB > 256 KB
    CHECK(gc.auto_trigger_count() > base);
    CHECK(gc.last_stats().trigger_cause == gruagach::GcTriggerCause::SoftMemoryLimit);
    reset_collector(gc);
    std::printf("[PASS] test_soft_memory_limit_trigger\n");
}

void test_sync_and_async_cyclic_reclamation(gruagach::Collector& gc) {
    // Sync mode
    reset_collector(gc);
    CountedNode::live_count.store(0, std::memory_order_relaxed);
    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.min_heap_bytes = 128 * 1024;
    cfg.min_gc_interval_ms = 0;
    gc.configure(cfg);

    const std::uint64_t base_sync = gc.auto_trigger_count();
    alloc_cyclic_garbage(1200);  // 2400 nodes (~600 KB)
    CHECK(gc.auto_trigger_count() > base_sync);
    CHECK(CountedNode::live_count.load(std::memory_order_relaxed) < 2400);

    // Async mode
    reset_collector(gc);
    CountedNode::live_count.store(0, std::memory_order_relaxed);
    cfg.auto_mode = gruagach::AutoCollectMode::Async;
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::OnTrigger;
    gc.configure(cfg);

    const std::uint64_t base_async = gc.auto_trigger_count();
    for (int i = 0; i < 6; ++i) {
        alloc_cyclic_garbage(400);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        gc.wait_for_collection();
    }
    gc.wait_for_collection();
    gc.process_deletes();
    CHECK(gc.auto_trigger_count() > base_async);
    CHECK(CountedNode::live_count.load(std::memory_order_relaxed) < 4800);
    reset_collector(gc);
    std::printf("[PASS] test_sync_and_async_cyclic_reclamation\n");
}

void test_auto_delete_policies(gruagach::Collector& gc) {
    // Explicit: pending_deletes_ stays populated until user calls process_deletes().
    reset_collector(gc);
    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Async;
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::Explicit;
    cfg.min_heap_bytes = 128 * 1024;
    cfg.min_gc_interval_ms = 0;
    gc.configure(cfg);

    alloc_garbage_batch(1000);
    gc.wait_for_collection();
    CHECK(gc.pending_delete_count() > 0);

    // BoundedOnTrigger: verify process_deletes_bounded caps destructors per call.
    const std::size_t pending_before = gc.pending_delete_count();
    CHECK(pending_before > 32);
    const std::size_t batch = gc.process_deletes_bounded(16);
    CHECK(batch == 16);
    CHECK(gc.pending_delete_count() == pending_before - 16);

    // Drain remaining with OnTrigger on a large allocation slow path.
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::OnTrigger;
    cfg.min_heap_bytes = 64 * 1024 * 1024;
    gc.configure(cfg);
    alloc_large_garbage(1);
    CHECK(gc.pending_delete_count() == 0);

    reset_collector(gc);
    std::printf("[PASS] test_auto_delete_policies\n");
}

void test_min_gc_interval_cooldown(gruagach::Collector& gc) {
    reset_collector(gc);
    gruagach::GcRoot<GarbageNode> head(build_live_chain(1000));

    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.min_heap_bytes = 512 * 1024;
    cfg.alloc_trigger_bytes = 64 * 1024;
    cfg.min_gc_interval_ms = 200;  // Long cooldown prevents thrashing below 2x target
    gc.configure(cfg);

    // Fresh cycle sets last_gc_end_us_ = now.
    gc.collect();
    const std::uint64_t base = gc.auto_trigger_count();

    // Allocate above alloc_trigger_bytes & min_heap_bytes, but strictly below 2x target:
    // normal cooldown must block thrashing.
    alloc_garbage_batch(500);  // ~128 KB -> total ~384 KB < 2 * 512 KB
    CHECK(gc.auto_trigger_count() == base);

    // Crossing >= 2x target (~1 MB) after 1 ms bypasses cooldown to cap runaway bursts.
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    alloc_garbage_batch(3500);  // ~896 KB -> total > 1 MB
    CHECK(gc.auto_trigger_count() > base);

    reset_collector(gc);
    std::printf("[PASS] test_min_gc_interval_cooldown\n");
}

void test_periodic_watcher_trigger(gruagach::Collector& gc) {
    reset_collector(gc);
    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Async;
    cfg.min_heap_bytes = 64 * 1024 * 1024;
    cfg.min_gc_interval_ms = 10;
    cfg.max_gc_interval_ms = 40;
    gc.configure(cfg);

    // Allocate garbage without hitting heap threshold; watcher must fire PeriodicTimer.
    alloc_garbage_batch(200);
    const std::uint64_t base = gc.auto_trigger_count();

    bool fired = false;
    for (int i = 0; i < 30; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (gc.auto_trigger_count() > base) {
            fired = true;
            break;
        }
    }
    gc.wait_for_collection();
    gc.process_deletes();
    CHECK(fired);
    CHECK(gc.last_stats().trigger_cause == gruagach::GcTriggerCause::PeriodicTimer);

    // Idle check: with no new allocations, periodic timer should stay quiet.
    const std::uint64_t after_idle_base = gc.auto_trigger_count();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    gc.wait_for_collection();
    CHECK(gc.auto_trigger_count() == after_idle_base);

    reset_collector(gc);
    std::printf("[PASS] test_periodic_watcher_trigger\n");
}

void test_os_memory_pressure_and_simulation(gruagach::Collector& gc) {
    reset_collector(gc);
    const auto snap = gc.query_memory_pressure();
    CHECK(snap.valid);
    CHECK(snap.total_bytes > 0);
    CHECK(snap.available_percent <= 100);
    CHECK(snap.process_rss_bytes > 0);
    CHECK(gruagach::memory_pressure_level_name(snap.level) != nullptr);

    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.min_heap_bytes = 128 * 1024;
    cfg.heap_growth_percent = 100;
    cfg.pressure_growth_divisor = 4;  // Warning: 100% -> 25%
    cfg.min_gc_interval_ms = 5000;    // Huge cooldown to verify Critical bypass
    gc.configure(cfg);

    gruagach::GcRoot<GarbageNode> head(build_live_chain(1000));
    gc.collect();
    const std::size_t normal_target = gc.next_auto_trigger_bytes();

    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Warning, true);
    const std::size_t warn_target = gc.next_auto_trigger_bytes();
    CHECK(warn_target < normal_target);

    // Critical must shrink target to live bytes (0% growth) AND bypass 5s cooldown.
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Critical, true);
    const std::size_t crit_target = gc.next_auto_trigger_bytes();
    CHECK(crit_target < warn_target);

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::uint64_t base = gc.auto_trigger_count();
    alloc_garbage_batch(50);
    CHECK(gc.auto_trigger_count() > base);
    CHECK(gc.last_stats().trigger_cause == gruagach::GcTriggerCause::OsMemoryPressure);
    CHECK(gc.last_stats().pressure_level == gruagach::MemoryPressureLevel::Critical);

    // Reset simulated pressure and verify target expands back above warning/critical.
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    const std::size_t restored_target = gc.next_auto_trigger_bytes();
    CHECK(restored_target > warn_target);
    CHECK(restored_target >= normal_target);

    reset_collector(gc);
    std::printf("[PASS] test_os_memory_pressure_and_simulation (total=%lluM avail=%u%% rss=%lluM cgroup=%d)\n",
                static_cast<unsigned long long>(snap.total_bytes / (1024ULL * 1024ULL)),
                snap.available_percent,
                static_cast<unsigned long long>(snap.process_rss_bytes / (1024ULL * 1024ULL)),
                snap.cgroup_limited ? 1 : 0);
}

void test_gc_log_cause_labels(gruagach::Collector& gc) {
    reset_collector(gc);
    CaptureSink sink;
    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.min_heap_bytes = 128 * 1024;
    cfg.min_gc_interval_ms = 0;
    cfg.log.level = gruagach::GcLogLevel::Info;
    cfg.log.sink = &CaptureSink::callback;
    cfg.log.sink_user_data = &sink;
    gc.configure(cfg);

    // 1. Auto Heap Threshold
    alloc_garbage_batch(1000);
    gc.flush_logs();
    std::string out = sink.snapshot();
    CHECK(out.find("Auto Heap Threshold") != std::string::npos);

    // 2. Auto Soft Limit
    sink.clear();
    cfg.min_heap_bytes = 64 * 1024 * 1024;
    cfg.soft_memory_limit_bytes = 256 * 1024;
    cfg.soft_limit_trigger_percent = 50;
    gc.configure(cfg);
    alloc_large_garbage(8);
    gc.flush_logs();
    out = sink.snapshot();
    CHECK(out.find("Auto Soft Limit") != std::string::npos);

    // 3. OS Memory Pressure
    sink.clear();
    cfg.soft_memory_limit_bytes = 0;
    gc.configure(cfg);
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Critical, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    alloc_garbage_batch(50);
    gc.flush_logs();
    out = sink.snapshot();
    CHECK(out.find("OS Memory Pressure") != std::string::npos);

    // 4. Auto Periodic
    sink.clear();
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    cfg.auto_mode = gruagach::AutoCollectMode::Async;
    cfg.max_gc_interval_ms = 30;
    gc.configure(cfg);
    alloc_garbage_batch(50);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    gc.wait_for_collection();
    gc.flush_logs();
    out = sink.snapshot();
    CHECK(out.find("Auto Periodic") != std::string::npos);

    reset_collector(gc);
    std::printf("[PASS] test_gc_log_cause_labels\n");
}

void test_multithreaded_auto_gc_with_os_watcher(gruagach::Collector& gc) {
    reset_collector(gc);
    CountedNode::live_count.store(0, std::memory_order_relaxed);

    auto cfg = base_manual_config();
    cfg.auto_mode = gruagach::AutoCollectMode::Async;
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::BoundedOnTrigger;
    cfg.max_deletes_per_trigger = 128;
    cfg.min_heap_bytes = 256 * 1024;
    cfg.heap_growth_percent = 100;
    cfg.min_gc_interval_ms = 5;
    cfg.enable_os_memory_pressure = true;
    cfg.memory_pressure_poll_ms = 50;
    gc.configure(cfg);

    const std::uint64_t base = gc.auto_trigger_count();
    constexpr int kThreads = 4;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([]() {
            for (int round = 0; round < 10; ++round) {
                alloc_cyclic_garbage(150);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    gc.wait_for_collection();
    gc.process_deletes();
    CHECK(gc.auto_trigger_count() > base);

    const std::size_t drained = gc.drain_all();
    (void)drained;
    CHECK(gc.bytes_allocated() == 0);
    CHECK(CountedNode::live_count.load(std::memory_order_relaxed) == 0);

    reset_collector(gc);
    std::printf("[PASS] test_multithreaded_auto_gc_with_os_watcher\n");
}

}  // namespace

int main() {
    auto& gc = gruagach::Collector::instance();

    test_manual_default_no_auto_triggers(gc);
    test_legacy_threshold_shorthand(gc);
    test_gogc_growth_percent_scaling(gc);
    test_min_heap_floor(gc);
    test_alloc_rate_trigger(gc);
    test_soft_memory_limit_trigger(gc);
    test_sync_and_async_cyclic_reclamation(gc);
    test_auto_delete_policies(gc);
    test_min_gc_interval_cooldown(gc);
    test_periodic_watcher_trigger(gc);
    test_os_memory_pressure_and_simulation(gc);
    test_gc_log_cause_labels(gc);
    test_multithreaded_auto_gc_with_os_watcher(gc);

    std::printf("ALL AUTO-TRIGGER TESTS PASSED!\n");
    return 0;
}
