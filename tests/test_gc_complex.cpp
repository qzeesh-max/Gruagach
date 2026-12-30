#include "gruagach/gruagach.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <optional>
#include <stdexcept>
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

struct ChainNode {
    int id = 0;
    GC_PTR(ChainNode) next;
    explicit ChainNode(int i) : id(i) {}
    ~ChainNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct DagNode {
    int id = 0;
    GC_MANAGED DagNode* left = nullptr;
    GC_MANAGED DagNode* right = nullptr;
    GC_MANAGED std::vector<DagNode*> vec_raw;
    std::vector<GC_PTR(DagNode)> vec_smart;
    std::optional<GC_PTR(DagNode)> opt;
    GC_MANAGED std::atomic<DagNode*> atom{nullptr};
    std::array<GC_PTR(DagNode), 2> arr{};
    explicit DagNode(int i) : id(i) {}
    ~DagNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct MiBase1 {
    int b1 = 1;
    GC_MANAGED ChainNode* child1 = nullptr;
    virtual ~MiBase1() = default;
};

struct MiBase2 {
    int b2 = 2;
    GC_PTR(ChainNode) child2;
    virtual ~MiBase2() = default;
};

struct MiDerived : MiBase1, MiBase2 {
    int d = 3;
    ~MiDerived() override {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) AlignedCrtp : gruagach::Collectable {
    std::uint64_t val = 0;
    GC_PTR(ChainNode) child;
    AlignedCrtp(std::uint64_t v, bool fail) : val(v) {
        if (fail) {
            throw std::runtime_error("aligned crtp ctor failure");
        }
    }
    ~AlignedCrtp() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct NonAlignedCrtpThrowing : gruagach::Collectable {
    explicit NonAlignedCrtpThrowing(bool fail) {
        if (fail) {
            throw std::runtime_error("crtp ctor failure");
        }
    }
    ~NonAlignedCrtpThrowing() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct UntypedThrowing {
    explicit UntypedThrowing(bool fail) {
        if (fail) {
            throw std::runtime_error("untyped ctor failure");
        }
    }
    ~UntypedThrowing() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) AlignedUntypedThrowing {
    explicit AlignedUntypedThrowing(bool fail) {
        if (fail) {
            throw std::runtime_error("aligned untyped ctor failure");
        }
    }
    ~AlignedUntypedThrowing() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) AlignedThrowing {
    explicit AlignedThrowing(bool fail) {
        if (fail) {
            throw std::runtime_error("aligned tag ctor failure");
        }
    }
    ~AlignedThrowing() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

static std::atomic<bool> g_spawned_once{false};
struct ReentrantDtor {
    ~ReentrantDtor() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
        bool expected = false;
        if (g_spawned_once.compare_exchange_strong(expected, true)) {
            // Allocate on main process during process_deletes() to confirm no deadlock.
            auto* extra = GC_NEW(ChainNode, 9999);
            (void)extra;
        }
    }
};

static ChainNode* g_unscanned_global = nullptr;

#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
}

[[gnu::noinline]] void alloc_deep_chain(int len) {
    ChainNode* head = nullptr;
    for (int i = 0; i < len; ++i) {
        auto* n = GC_NEW(ChainNode, i);
        n->next = head;
        head = n;
    }
    (void)head;
}

[[gnu::noinline]] void alloc_diamond_and_mixed_cycle() {
    auto* a = GC_NEW(DagNode, 1);
    auto* b = GC_NEW(DagNode, 2);
    auto* c = GC_NEW(DagNode, 3);
    auto* d = GC_NEW(DagNode, 4);
    a->left = b;
    a->right = c;
    b->vec_raw.push_back(d);
    c->vec_smart.emplace_back(d);
    d->opt = GC_PTR(DagNode)(a);
    d->atom.store(b, std::memory_order_release);
    d->arr[0] = c;
    d->arr[1] = a;
}

[[gnu::noinline]] void alloc_large_batch(int count) {
    for (int i = 0; i < count; ++i) {
        auto* n = GC_NEW(ChainNode, i);
        (void)n;
    }
}

[[gnu::noinline]] void test_untyped_conservative_holder(gruagach::Collector& gc) {
    struct UntypedBuf {
        void* slots[8];
    };
    struct alignas(64) AlignedUntypedBuf {
        void* slots[8];
    };

    g_destroyed = 0;
    auto* untyped = new (gruagach::gc_untyped) UntypedBuf{};
    auto* untyped_aligned = new (gruagach::gc_untyped) AlignedUntypedBuf{};
    CHECK((reinterpret_cast<std::uintptr_t>(untyped_aligned) % 64) == 0);

    untyped->slots[2] = GC_NEW(ChainNode, 501);
    untyped_aligned->slots[1] = GC_NEW(ChainNode, 502);
    scrub_stack();
    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(g_destroyed.load() == 0);
    CHECK(static_cast<ChainNode*>(untyped->slots[2])->id == 501);
    CHECK(static_cast<ChainNode*>(untyped_aligned->slots[1])->id == 502);
}

[[gnu::noinline]] void test_mi_interior_root(gruagach::Collector& gc) {
    g_destroyed = 0;
    MiDerived* d = GC_NEW(MiDerived);
    d->child1 = GC_NEW(ChainNode, 11);
    d->child2 = GC_NEW(ChainNode, 22);
    MiBase2* volatile b2 = static_cast<MiBase2*>(d);
    // Ensure MiBase2 is actually at a non-zero offset inside MiDerived.
    CHECK(reinterpret_cast<const std::byte*>(b2) != reinterpret_cast<const std::byte*>(d));
    d = nullptr;
    scrub_stack();

    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(b2->child2->id == 22);
    CHECK(dynamic_cast<MiDerived*>(b2)->child1->id == 11);
}

[[gnu::noinline]] void alloc_global_for_scan_toggle() {
    g_unscanned_global = GC_NEW(ChainNode, 777);
}

[[gnu::noinline]] void alloc_aligned_crtp_and_throw() {
    auto* ok = GC_NEW(AlignedCrtp, 42, false);
    CHECK((reinterpret_cast<std::uintptr_t>(ok) % 64) == 0);
    CHECK(ok->gc_descriptor().ptr_offset_count == 1);
    ok->child = GC_NEW(ChainNode, 88);

    bool threw1 = false;
    try {
        (void)GC_NEW(AlignedCrtp, 99, true);
    } catch (const std::runtime_error&) {
        threw1 = true;
    }
    CHECK(threw1);

    bool threw2 = false;
    try {
        (void)GC_NEW(AlignedThrowing, true);
    } catch (const std::runtime_error&) {
        threw2 = true;
    }
    CHECK(threw2);

    bool threw3 = false;
    try {
        (void)GC_NEW(NonAlignedCrtpThrowing, true);
    } catch (const std::runtime_error&) {
        threw3 = true;
    }
    CHECK(threw3);

    bool threw4 = false;
    try {
        (void)new (gruagach::gc_untyped) UntypedThrowing(true);
    } catch (const std::runtime_error&) {
        threw4 = true;
    }
    CHECK(threw4);

    bool threw5 = false;
    try {
        (void)new (gruagach::gc_untyped) AlignedUntypedThrowing(true);
    } catch (const std::runtime_error&) {
        threw5 = true;
    }
    CHECK(threw5);
}

[[gnu::noinline]] void alloc_reentrant_dtor() {
    auto* r = GC_NEW(ReentrantDtor);
    (void)r;
}

[[gnu::noinline]] void test_explicit_root_api(gruagach::Collector& gc) {
    CHECK(!gc.add_root(nullptr));
    gc.remove_root(nullptr);

    // Removing an unregistered slot safely scans the full table and returns.
    void* bogus_slot = nullptr;
    gc.remove_root(&bogus_slot);

    // Fill the explicit root table to capacity and verify overflow returns false.
    void* slots[gruagach::Collector::kMaxExplicitRoots + 1]{};
    std::size_t registered = 0;
    for (std::size_t i = 0; i < gruagach::Collector::kMaxExplicitRoots; ++i) {
        if (gc.add_root(&slots[i])) {
            ++registered;
        }
    }
    CHECK(registered == gruagach::Collector::kMaxExplicitRoots);
    CHECK(!gc.add_root(&slots[gruagach::Collector::kMaxExplicitRoots]));
    for (std::size_t i = 0; i < gruagach::Collector::kMaxExplicitRoots; ++i) {
        gc.remove_root(&slots[i]);
    }

    gruagach::GcRoot<ChainNode> r1(GC_NEW(ChainNode, 1));
    gruagach::GcRoot<ChainNode> r2;
    CHECK(!static_cast<bool>(r2));
    r2 = GC_NEW(ChainNode, 2);
    CHECK(static_cast<bool>(r2));
    CHECK((*r1).id == 1);
    CHECK(r2.get()->id == 2);
    ChainNode* raw = r2;
    CHECK(raw->id == 2);

    scrub_stack();
    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
}

void test_async_overlap_and_thread_churn(gruagach::Collector& gc) {
    CHECK(gc.process_deletes() == 0);

    std::atomic<bool> stop{false};
    std::thread spawner([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            std::thread short_lived([]() {
                auto* n = GC_NEW(ChainNode, 123);
                (void)n;
            });
            short_lived.join();
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    });

    for (int i = 0; i < 8; ++i) {
        alloc_large_batch(256);
        if (gc.collect_async()) {
            // Attempting a second overlapping async collect must safely return false.
            const bool second = gc.collect_async();
            (void)second;
            (void)gc.is_collecting();
            gc.wait_for_collection();
            gc.process_deletes();
        }
    }

    stop.store(true, std::memory_order_release);
    spawner.join();
    (void)gc.last_stats();
    (void)gc.bytes_allocated();
}

}  // namespace

int main() {
    g_main_pid = gruagach::current_process_id();
    auto& gc = gruagach::Collector::instance();

    // 0. Empty heap collect exercises zero-object fast path in forked child.
    {
        auto empty_st = gc.collect();
        CHECK(empty_st.collected_objects == 0);
        CHECK(empty_st.live_objects == 0);
    }

    // 1. Deep linked chain (tests iterative BFS worklist without stack overflow).
    g_destroyed = 0;
    alloc_deep_chain(5000);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 5000);
        CHECK(g_destroyed.load() == 5000);
        CHECK(g_wrong_pid.load() == 0);
    }

    // 2. Diamond DAG + mixed-holder cycle (no double free).
    g_destroyed = 0;
    alloc_diamond_and_mixed_cycle();
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 4);
        CHECK(g_destroyed.load() == 4);
    }

    // 3. Large unreachable batch (> 3 * kBatchCap=256 pipe batches).
    g_destroyed = 0;
    alloc_large_batch(800);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 800);
        CHECK(g_destroyed.load() == 800);
    }

    // 4. Untyped conservative heap allocations keep referenced typed objects alive.
    test_untyped_conservative_holder(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 4);
        CHECK(g_destroyed.load() == 2);
    }

    // 5. Multiple inheritance interior pointer rooting (MiBase2* keeps MiDerived + MiBase1::child1 alive).
    test_mi_interior_root(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 3);
        CHECK(g_destroyed.load() == 3);
    }

    // 6. Disabling scan_globals allows unrooted global to be collected.
    g_destroyed = 0;
    gc.configure({.scan_globals = false});
    CHECK(!gc.config().scan_globals);
    alloc_global_for_scan_toggle();
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 1);
        CHECK(g_destroyed.load() == 1);
    }
    g_unscanned_global = nullptr;
    gc.configure({.scan_globals = true});
    CHECK(gc.config().scan_globals);

    // 7. Over-aligned deducing-this Collectable + throwing aligned constructors.
    g_destroyed = 0;
    alloc_aligned_crtp_and_throw();
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 2);
        CHECK(g_destroyed.load() == 2);
    }

    // 8. Re-entrant allocation inside a destructor during process_deletes().
    g_destroyed = 0;
    g_spawned_once = false;
    alloc_reentrant_dtor();
    scrub_stack();
    gc.collect();
    CHECK(g_destroyed.load() == 1);
    scrub_stack();
    gc.collect();
    CHECK(g_destroyed.load() == 2);

    // 9. Explicit GcRoot API edge cases.
    g_destroyed = 0;
    test_explicit_root_api(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 2);
        CHECK(g_destroyed.load() == 2);
    }

    // 10. Async overlap + short-lived thread spawn/exit churn.
    test_async_overlap_and_thread_churn(gc);
    scrub_stack();
    gc.collect();
    CHECK(g_wrong_pid.load() == 0);

    // 11. Stage 3: Large leaf MADV_DONTFORK / VM_INHERIT_NONE isolation + safety.
    {
        struct Leaf256K {
            std::byte data[256 * 1024];
        };
        struct alignas(65536) AlignedLeaf256K {
            std::byte data[256 * 1024];
        };
        struct TinyChild {
            int id = 0;
            explicit TinyChild(int v) : id(v) {}
        };
        struct NonLeaf256K {
            GC_PTR(TinyChild) ref;
            std::byte data[256 * 1024];
        };
        struct Stage3Holder {
            GC_PTR(Leaf256K) leaf;
            GC_PTR(AlignedLeaf256K) aleaf;
            GC_PTR(NonLeaf256K) non_leaf;
            GC_MANAGED void* untyped = nullptr;
        };

        gc.drain_all();
        CHECK(gc.dontfork_bytes() == 0);

        {
            gruagach::GcRoot<Stage3Holder> holder(GC_NEW(Stage3Holder));
            auto* leaf = GC_NEW(Leaf256K);
            auto* aleaf = GC_NEW(AlignedLeaf256K);
            CHECK(reinterpret_cast<std::uintptr_t>(aleaf) % 65536 == 0);
            auto* nleaf = GC_NEW(NonLeaf256K);
            auto* child = GC_NEW(TinyChild, 999);
            nleaf->ref = child;
            void* untyped = operator new(256 * 1024, gruagach::gc_untyped);

            holder->leaf = leaf;
            holder->aleaf = aleaf;
            holder->non_leaf = nleaf;
            holder->untyped = untyped;

            const std::size_t df = gc.dontfork_bytes();
#if defined(__linux__) || defined(__APPLE__)
            // Both leaf and over-aligned leaf must be excluded from fork inheritance.
            // Neither NonLeaf256K nor gc_untyped may be counted.
            CHECK(df >= 400 * 1024 && df <= 600 * 1024);
#else
            CHECK(df == 0);
#endif
            // Concurrent tail-page mutation while forked child traces.
            CHECK(gc.collect_async());
            for (std::size_t off = 0; off < sizeof(leaf->data); off += 4096) {
                leaf->data[off] = std::byte{0x5A};
                aleaf->data[off] = std::byte{0xA5};
            }
            gc.wait_for_collection();
            gc.process_deletes();
            CHECK(nleaf->ref != nullptr && nleaf->ref->id == 999);
        }

        scrub_stack();
        gc.drain_all();
        CHECK(gc.dontfork_bytes() == 0);
    }

    // 12. Stage 3: Adaptive geometric slab growth (256KB -> 512KB -> 1MB -> 2MB).
    {
        struct SlabItem {
            std::uint64_t x[8]{};
        };
        const std::size_t before_chunks = gc.slab_chunk_count();
        // ~10 MB of 128B slots (80,000 objects) would take 40+ fixed 256 KB slabs.
        // With geometric growth it takes far fewer (<= 16).
        for (int i = 0; i < 80'000; ++i) {
            volatile auto* p = GC_NEW(SlabItem);
            (void)p;
        }
        const std::size_t added = gc.slab_chunk_count() - before_chunks;
        CHECK(added <= 16);
        scrub_stack();
        gc.drain_all();
    }

    std::printf("test_gc_complex PASSED\n");
    return 0;
}
