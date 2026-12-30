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

// Note: This test intentionally NEVER calls collect(), collect_async(), or
// drain_all(). It verifies that ~Collector() automatically performs a full
// heap drain on normal program exit, while avoiding fork() and conservative
// stack scanning so strict Valgrind Memcheck passes with zero suppressions.

namespace {

std::int64_t g_main_pid = 0;
std::atomic<int> g_constructed{0};
std::atomic<int> g_destroyed{0};
std::atomic<int> g_wrong_pid_dtors{0};
std::atomic<int> g_raw_buffers_alive{0};
std::atomic<int> g_aborted_dtors{0};
std::atomic<int> g_reentrant_spawned{0};
std::atomic<int> g_dep_order_failures{0};
std::atomic<int> g_dep_seq{0};

struct ExitDepNode : gruagach::Collectable {
    const char* name = "";
    bool alive = false;
    int seq = -1;
    std::string tag;
    int* buf = nullptr;
    GC_PTR(ExitDepNode) dep;

    explicit ExitDepNode(const char* n) : name(n), alive(true), tag(std::string("dep-") + n) {
        buf = new int[32]{};
        buf[0] = 0x5A5A;
        g_constructed.fetch_add(1, std::memory_order_relaxed);
        g_raw_buffers_alive.fetch_add(1, std::memory_order_relaxed);
    }

    ~ExitDepNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_dtors.fetch_add(1, std::memory_order_relaxed);
        }
        if (dep != nullptr) {
            // Referrer MUST be destroyed while dependee is still alive & intact.
            if (!dep->alive || dep->buf == nullptr || dep->buf[0] != 0x5A5A || dep->tag.empty()) {
                g_dep_order_failures.fetch_add(1, std::memory_order_relaxed);
            }
        }
        seq = g_dep_seq.fetch_add(1, std::memory_order_relaxed);
        alive = false;
        delete[] buf;
        buf = nullptr;
        g_raw_buffers_alive.fetch_sub(1, std::memory_order_relaxed);
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ExitNode : gruagach::Collectable {
    int id = 0;
    std::string label;
    std::vector<int> values;
    int* raw_buf = nullptr;
    GC_PTR(ExitNode) next;

    explicit ExitNode(int i) : id(i), label("exit-node-" + std::to_string(i)), values(12, i) {
        raw_buf = new int[128]{};
        raw_buf[0] = i;
        g_constructed.fetch_add(1, std::memory_order_relaxed);
        g_raw_buffers_alive.fetch_add(1, std::memory_order_relaxed);
    }

    ~ExitNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_dtors.fetch_add(1, std::memory_order_relaxed);
        }
        delete[] raw_buf;
        g_raw_buffers_alive.fetch_sub(1, std::memory_order_relaxed);
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ExitLargeObj {
    std::byte payload[48 * 1024]{};
    std::uint64_t* aux = nullptr;

    explicit ExitLargeObj(std::byte fill) {
        payload[0] = fill;
        aux = new std::uint64_t[64]{};
        g_constructed.fetch_add(1, std::memory_order_relaxed);
        g_raw_buffers_alive.fetch_add(1, std::memory_order_relaxed);
    }

    ~ExitLargeObj() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_dtors.fetch_add(1, std::memory_order_relaxed);
        }
        delete[] aux;
        g_raw_buffers_alive.fetch_sub(1, std::memory_order_relaxed);
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) ExitAlignedObj {
    std::uint64_t words[8]{};

    explicit ExitAlignedObj(std::uint64_t v) {
        words[0] = v;
        g_constructed.fetch_add(1, std::memory_order_relaxed);
    }

    ~ExitAlignedObj() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_dtors.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ExitThrowingObj {
    explicit ExitThrowingObj(bool fail) {
        if (fail) {
            throw std::runtime_error("exit drain ctor failure");
        }
    }

    ~ExitThrowingObj() {
        g_aborted_dtors.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) ExitAlignedThrowingObj {
    std::uint64_t words[8]{};

    explicit ExitAlignedThrowingObj(bool fail) {
        if (fail) {
            throw std::runtime_error("aligned exit drain ctor failure");
        }
    }

    ~ExitAlignedThrowingObj() {
        g_aborted_dtors.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ExitReentrantObj {
    int remaining = 0;

    explicit ExitReentrantObj(int r) : remaining(r) {
        g_constructed.fetch_add(1, std::memory_order_relaxed);
    }

    ~ExitReentrantObj() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_dtors.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
        if (remaining > 0) {
            g_reentrant_spawned.fetch_add(1, std::memory_order_relaxed);
            auto* next = GC_NEW(ExitReentrantObj, remaining - 1);
            (void)next;
        }
    }
};

// Registered BEFORE Collector::instance() is constructed so this callback runs
// STRICTLY AFTER ~Collector() and ~SlabAllocator() per C++ [basic.start.term].
void verify_exit_drain() noexcept {
    const int constructed = g_constructed.load(std::memory_order_relaxed);
    const int destroyed = g_destroyed.load(std::memory_order_relaxed);
    const int wrong_pid = g_wrong_pid_dtors.load(std::memory_order_relaxed);
    const int raw_alive = g_raw_buffers_alive.load(std::memory_order_relaxed);
    const int aborted_dtors = g_aborted_dtors.load(std::memory_order_relaxed);
    const int spawned = g_reentrant_spawned.load(std::memory_order_relaxed);
    const int dep_failures = g_dep_order_failures.load(std::memory_order_relaxed);

    if (constructed <= 0 || destroyed != constructed || wrong_pid != 0 ||
        raw_alive != 0 || aborted_dtors != 0 || spawned != 3 || dep_failures != 0) {
        std::fprintf(stderr,
                     "verify_exit_drain FAILED: constructed=%d destroyed=%d "
                     "wrong_pid=%d raw_alive=%d aborted_dtors=%d spawned=%d dep_failures=%d\n",
                     constructed, destroyed, wrong_pid, raw_alive, aborted_dtors, spawned, dep_failures);
        std::_Exit(1);
    }
    std::printf("test_gc_exit_drain: ALL PASSED (auto-drained %d objects on exit)\n", destroyed);
}

}  // namespace

int main() {
    if (std::atexit(verify_exit_drain) != 0) {
        std::fprintf(stderr, "std::atexit failed\n");
        return 1;
    }

    g_main_pid = gruagach::current_process_id();
    auto& gc = gruagach::Collector::instance();
    if (!gc.config().drain_on_exit) {
        std::fprintf(stderr, "Expected drain_on_exit to default to true\n");
        return 1;
    }

    // 1. 500 small cyclic nodes owning std::string, std::vector, and raw new int[128].
    constexpr int kSmallCount = 500;
    std::vector<ExitNode*> nodes;
    nodes.reserve(kSmallCount);
    for (int i = 0; i < kSmallCount; ++i) {
        nodes.push_back(GC_NEW(ExitNode, i));
    }
    for (int i = 0; i < kSmallCount; ++i) {
        nodes[static_cast<std::size_t>(i)]->next =
            nodes[static_cast<std::size_t>((i + 1) % kSmallCount)];
    }

    // 2. 16 large (> 16 KB) direct-mapped objects owning raw buffers.
    for (int i = 0; i < 16; ++i) {
        auto* large = GC_NEW(ExitLargeObj, static_cast<std::byte>(i));
        (void)large;
    }

    // 3. 8 over-aligned (64-byte) objects.
    for (int i = 0; i < 8; ++i) {
        auto* aligned = GC_NEW(ExitAlignedObj, static_cast<std::uint64_t>(i));
        if ((reinterpret_cast<std::uintptr_t>(aligned) % 64) != 0) {
            std::fprintf(stderr, "Alignment violation in ExitAlignedObj\n");
            return 1;
        }
    }

    // 4. 10 aborted throwing-constructor allocations (regular + over-aligned).
    int caught = 0;
    for (int i = 0; i < 5; ++i) {
        try {
            (void)GC_NEW(ExitThrowingObj, true);
        } catch (const std::runtime_error&) {
            ++caught;
        }
        try {
            (void)GC_NEW(ExitAlignedThrowingObj, true);
        } catch (const std::runtime_error&) {
            ++caught;
        }
    }
    if (caught != 10) {
        std::fprintf(stderr, "Expected 10 caught exceptions, got %d\n", caught);
        return 1;
    }

    // 5. 4 worker threads populating multiple TLABs and intake_shards_.
    std::vector<std::thread> workers;
    workers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([t]() {
            for (int i = 0; i < 200; ++i) {
                auto* n = GC_NEW(ExitNode, 10000 + t * 1000 + i);
                (void)n;
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    // 6. Re-entrant destructor spawning 3 more managed objects during exit drain.
    auto* reentrant = GC_NEW(ExitReentrantObj, 3);
    (void)reentrant;

    // 7. Dependency DAG chain (A -> B -> C) verified during automatic exit drain.
    auto* dep_c = GC_NEW(ExitDepNode, "C");
    auto* dep_b = GC_NEW(ExitDepNode, "B");
    auto* dep_a = GC_NEW(ExitDepNode, "A");
    dep_a->dep = dep_b;
    dep_b->dep = dep_c;

    // Return with all 1,331 live objects still managed by Gruagach.
    return 0;
}
