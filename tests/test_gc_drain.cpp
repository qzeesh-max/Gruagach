#include "gruagach/gruagach.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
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

std::int64_t g_main_pid = 0;
std::atomic<int> g_destroyed{0};
std::atomic<int> g_wrong_pid{0};
std::atomic<int> g_raw_buffers_alive{0};
std::atomic<int> g_aborted_dtors{0};
std::atomic<int> g_reentrant_spawned{0};

struct DrainNode : gruagach::Collectable {
    int id = 0;
    std::string label;
    std::vector<int> data;
    int* raw_buf = nullptr;
    GC_PTR(DrainNode) next;

    explicit DrainNode(int i) : id(i), label("node-" + std::to_string(i)), data(8, i) {
        raw_buf = new int[128]{};
        raw_buf[0] = i;
        g_raw_buffers_alive.fetch_add(1, std::memory_order_relaxed);
    }

    ~DrainNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        delete[] raw_buf;
        g_raw_buffers_alive.fetch_sub(1, std::memory_order_relaxed);
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct LargeDrainObj {
    std::byte payload[48 * 1024]{};
    std::uint64_t* aux = nullptr;

    explicit LargeDrainObj(std::byte fill) {
        payload[0] = fill;
        aux = new std::uint64_t[64]{};
        g_raw_buffers_alive.fetch_add(1, std::memory_order_relaxed);
    }

    ~LargeDrainObj() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        delete[] aux;
        g_raw_buffers_alive.fetch_sub(1, std::memory_order_relaxed);
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) AlignedDrainObj {
    std::uint64_t words[8]{};

    explicit AlignedDrainObj(std::uint64_t v) { words[0] = v; }

    ~AlignedDrainObj() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ThrowingDrainObj {
    explicit ThrowingDrainObj(bool fail) {
        if (fail) {
            throw std::runtime_error("drain ctor failure");
        }
    }

    ~ThrowingDrainObj() {
        g_aborted_dtors.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) AlignedThrowingDrainObj {
    std::uint64_t words[8]{};

    explicit AlignedThrowingDrainObj(bool fail) {
        if (fail) {
            throw std::runtime_error("aligned drain ctor failure");
        }
    }

    ~AlignedThrowingDrainObj() {
        g_aborted_dtors.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ReentrantDrainObj {
    int depth = 0;

    explicit ReentrantDrainObj(int d) : depth(d) {}

    ~ReentrantDrainObj() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
        auto& gc = gruagach::Collector::instance();

        // Re-entrant collector calls inside drain_all() must not deadlock.
        (void)gc.process_deletes();
        (void)gc.drain_all();
        (void)gc.collect_async();
        (void)gc.collect();

        if (depth > 0) {
            g_reentrant_spawned.fetch_add(1, std::memory_order_relaxed);
            auto* child = GC_NEW(ReentrantDrainObj, depth - 1);
            (void)child;
        }
    }
};

[[gnu::noinline]] void reset_counters() {
    g_destroyed.store(0, std::memory_order_relaxed);
    g_wrong_pid.store(0, std::memory_order_relaxed);
    g_raw_buffers_alive.store(0, std::memory_order_relaxed);
    g_aborted_dtors.store(0, std::memory_order_relaxed);
    g_reentrant_spawned.store(0, std::memory_order_relaxed);
}

[[gnu::noinline]] void test_config_default_and_roundtrip(gruagach::Collector& gc) {
    const auto initial = gc.config();
    CHECK(initial.drain_on_exit == true);

    gruagach::CollectorConfig mod = initial;
    mod.drain_on_exit = false;
    gc.configure(mod);
    CHECK(gc.config().drain_on_exit == false);

    gc.configure(initial);
    CHECK(gc.config().drain_on_exit == true);
}

[[gnu::noinline]] void test_small_cyclic_and_rooted_drain(gruagach::Collector& gc) {
    reset_counters();

    {
        constexpr int kCount = 200;
        std::vector<DrainNode*> nodes;
        nodes.reserve(kCount);
        for (int i = 0; i < kCount; ++i) {
            nodes.push_back(GC_NEW(DrainNode, i));
        }
        for (int i = 0; i < kCount; ++i) {
            nodes[static_cast<std::size_t>(i)]->next =
                nodes[static_cast<std::size_t>((i + 1) % kCount)];
        }
        gruagach::GcRoot<DrainNode> pinned(nodes[0]);
        CHECK(gc.live_object_count() == kCount);

        const std::size_t drained = gc.drain_all();
        CHECK(drained == kCount);
        CHECK(g_destroyed.load() == kCount);
        CHECK(g_raw_buffers_alive.load() == 0);
        CHECK(g_wrong_pid.load() == 0);
        CHECK(gc.live_object_count() == 0);
        CHECK(gc.bytes_allocated() == 0);
        pinned = nullptr;
    }
}

[[gnu::noinline]] void test_large_and_aligned_drain(gruagach::Collector& gc) {
    reset_counters();

    constexpr int kLarge = 8;
    constexpr int kAligned = 16;
    for (int i = 0; i < kLarge; ++i) {
        auto* p = GC_NEW(LargeDrainObj, static_cast<std::byte>(i));
        (void)p;
    }
    for (int i = 0; i < kAligned; ++i) {
        auto* p = GC_NEW(AlignedDrainObj, static_cast<std::uint64_t>(i));
        CHECK((reinterpret_cast<std::uintptr_t>(p) % 64) == 0);
    }

    const std::size_t drained = gc.drain_all();
    CHECK(drained == kLarge + kAligned);
    CHECK(g_destroyed.load() == kLarge + kAligned);
    CHECK(g_raw_buffers_alive.load() == 0);
    CHECK(g_wrong_pid.load() == 0);
    CHECK(gc.live_object_count() == 0);
    CHECK(gc.bytes_allocated() == 0);
}

[[gnu::noinline]] void test_aborted_allocations_skip_dtor(gruagach::Collector& gc) {
    reset_counters();

    int caught = 0;
    for (int i = 0; i < 6; ++i) {
        try {
            (void)GC_NEW(ThrowingDrainObj, true);
        } catch (const std::runtime_error&) {
            ++caught;
        }
        try {
            (void)GC_NEW(AlignedThrowingDrainObj, true);
        } catch (const std::runtime_error&) {
            ++caught;
        }
    }
    CHECK(caught == 12);

    const std::size_t drained = gc.drain_all();
    CHECK(drained == 0);
    CHECK(g_aborted_dtors.load() == 0);
    CHECK(gc.live_object_count() == 0);
    CHECK(gc.bytes_allocated() == 0);
}

[[gnu::noinline]] void alloc_dead_batch(int count) {
    for (int i = 0; i < count; ++i) {
        auto* n = GC_NEW(DrainNode, i);
        (void)n;
    }
}

[[gnu::noinline]] void test_combined_queues_drain(gruagach::Collector& gc) {
    reset_counters();

    // 1. Keep rooted survivors in track_head_.
    gruagach::GcRoot<DrainNode> root1(GC_NEW(DrainNode, 1));
    gruagach::GcRoot<DrainNode> root2(GC_NEW(DrainNode, 2));

    // 2. Allocate unreachable objects and queue them onto pending_deletes_.
    alloc_dead_batch(25);
    CHECK(gc.collect_async());
    gc.wait_for_collection();
    // Do NOT call process_deletes(): leave pending_deletes_ populated.

    // 3. Allocate fresh objects sitting in intake_shards_.
    for (int i = 0; i < 15; ++i) {
        auto* extra = GC_NEW(DrainNode, 100 + i);
        (void)extra;
    }

    const int expected_total = 2 + 25 + 15;
    const std::size_t drained = gc.drain_all();
    CHECK(drained == static_cast<std::size_t>(expected_total));
    CHECK(g_destroyed.load() == expected_total);
    CHECK(g_raw_buffers_alive.load() == 0);
    CHECK(g_wrong_pid.load() == 0);
    CHECK(gc.pending_delete_count() == 0);
    CHECK(gc.live_object_count() == 0);
    CHECK(gc.bytes_allocated() == 0);

    root1 = nullptr;
    root2 = nullptr;
}

[[gnu::noinline]] void test_multithreaded_drain(gruagach::Collector& gc) {
    reset_counters();

    constexpr int kThreads = 4;
    constexpr int kPerThread = 150;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([t]() {
            for (int i = 0; i < kPerThread; ++i) {
                auto* n = GC_NEW(DrainNode, t * 1000 + i);
                (void)n;
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    const int expected = kThreads * kPerThread;
    CHECK(gc.live_object_count() == static_cast<std::size_t>(expected));

    const std::size_t drained = gc.drain_all();
    CHECK(drained == static_cast<std::size_t>(expected));
    CHECK(g_destroyed.load() == expected);
    CHECK(g_raw_buffers_alive.load() == 0);
    CHECK(g_wrong_pid.load() == 0);
    CHECK(gc.live_object_count() == 0);
    CHECK(gc.bytes_allocated() == 0);
}

[[gnu::noinline]] void test_reentrant_destructor_drain(gruagach::Collector& gc) {
    reset_counters();

    // Depth 4 => initial object + 4 spawned descendants = 5 total destroyed.
    auto* root = GC_NEW(ReentrantDrainObj, 4);
    (void)root;

    const std::size_t drained = gc.drain_all();
    CHECK(drained == 5);
    CHECK(g_reentrant_spawned.load() == 4);
    CHECK(g_destroyed.load() == 5);
    CHECK(gc.live_object_count() == 0);
    CHECK(gc.bytes_allocated() == 0);
}

[[gnu::noinline]] void scrub_stack() {
    volatile std::uintptr_t buf[512]{};
    asm volatile("" : : "r"(buf) : "memory");
}

[[gnu::noinline]] void test_idempotent_and_post_drain_collect(gruagach::Collector& gc) {
    CHECK(gc.drain_all() == 0);
    CHECK(gc.drain_all() == 0);

    reset_counters();
    alloc_dead_batch(32);
    scrub_stack();
    const auto st = gc.collect();
    CHECK(st.collected_objects == 32);
    CHECK(g_destroyed.load() == 32);
    CHECK(g_raw_buffers_alive.load() == 0);
    CHECK(gc.live_object_count() == 0);
    CHECK(gc.bytes_allocated() == 0);
}

}  // namespace

int main() {
    g_main_pid = gruagach::current_process_id();
    auto& gc = gruagach::Collector::instance();

    test_config_default_and_roundtrip(gc);
    test_small_cyclic_and_rooted_drain(gc);
    test_large_and_aligned_drain(gc);
    test_aborted_allocations_skip_dtor(gc);
    test_combined_queues_drain(gc);
    test_multithreaded_drain(gc);
    test_reentrant_destructor_drain(gc);
    test_idempotent_and_post_drain_collect(gc);

    std::printf("test_gc_drain: ALL PASSED\n");
    return 0;
}
