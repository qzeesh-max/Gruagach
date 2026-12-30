#include "gruagach/gruagach.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <memory>
#include <optional>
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
std::atomic<int> g_corruptions{0};

struct Node {
    static constexpr std::uint64_t kLive = 0xA11CE5EED1234567ULL;
    static constexpr std::uint64_t kDead = 0xDEAD0000DEAD0000ULL;

    std::uint64_t canary = kLive;
    int id = 0;
    GC_PTR(Node) self;
    GC_MANAGED Node* next = nullptr;

    explicit Node(int i = 0) : id(i) {}
    ~Node() {
        canary = kDead;
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

// Structs with misleading .get() methods (must NOT be misidentified as GcPtr<T>).
struct TrickyGetInt {
    int magic = 42;
    GC_MANAGED Node* first = nullptr;
    GC_PTR(Node) second;
    int get() const { return magic; }
};

struct TrickyGetPtr {
    int dummy = 99;
    GC_MANAGED Node* first = nullptr;
    GC_PTR(Node) second;
    void* get() const { return const_cast<int*>(&dummy); }
};

struct TrickyHolder {
    std::vector<TrickyGetInt> vec_int;
    std::vector<TrickyGetPtr> vec_ptr;
    std::optional<TrickyGetPtr> opt_ptr;
};

struct NestedContainers {
    std::vector<std::vector<GC_PTR(Node)>> vv;
    std::optional<std::vector<GC_PTR(Node)>> ov;
    std::vector<std::optional<GC_PTR(Node)>> vo;
    std::vector<std::array<GC_PTR(Node), 2>> va;
    std::optional<std::optional<GC_PTR(Node)>> oo;
};

struct __attribute__((packed)) PackedHolder {
    char pad = 0x7F;
    GC_MANAGED Node* ptr = nullptr;
};

struct PoisonHolder {
    GC_MANAGED void* p1 = nullptr;
    GC_MANAGED void* p2 = nullptr;
    GC_MANAGED void* p3 = nullptr;
    GC_MANAGED void* p4 = nullptr;
    GC_MANAGED void* p5 = nullptr;
    GC_MANAGED void* p6 = nullptr;
    GC_MANAGED void* p7 = nullptr;
};

struct Empty {};
struct EmptyCrtp : gruagach::Collectable {};

static std::atomic<int> g_evil_runs{0};
struct EvilDtor {
    int depth = 0;
    explicit EvilDtor(int d = 0) : depth(d) {}
    ~EvilDtor() {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
        if (depth == 0) {
            g_evil_runs.fetch_add(1, std::memory_order_relaxed);
            auto& gc = gruagach::Collector::instance();
            // Exercise re-entrant collector calls directly from inside a destructor.
            (void)gc.process_deletes();
            auto* spawned = GC_NEW(Node, 8888);
            (void)spawned;
            (void)gc.collect_async();
            gc.wait_for_collection();
            (void)gc.process_deletes();
            (void)gc.collect();
        }
    }
};

struct CowNode {
    int id = 0;
    GC_MANAGED CowNode* next = nullptr;
    GC_MANAGED std::vector<CowNode*> edges;
    explicit CowNode(int i) : id(i) {}
    ~CowNode() { g_destroyed.fetch_add(1, std::memory_order_relaxed); }
};

#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
}

// 1. Misleading .get() method trap inside vector and optional.
[[gnu::noinline]] void test_tricky_get_trap(gruagach::Collector& gc) {
    g_destroyed = 0;
    auto* volatile h = GC_NEW(TrickyHolder);
    TrickyGetInt ti{};
    ti.first = GC_NEW(Node, 1);
    ti.second = GC_NEW(Node, 2);
    h->vec_int.push_back(ti);
    ti.first = nullptr;
    ti.second = nullptr;

    TrickyGetPtr tp{};
    tp.first = GC_NEW(Node, 3);
    tp.second = GC_NEW(Node, 4);
    h->vec_ptr.push_back(tp);
    tp.first = nullptr;
    tp.second = nullptr;

    TrickyGetPtr to{};
    to.first = GC_NEW(Node, 5);
    to.second = GC_NEW(Node, 6);
    h->opt_ptr = to;
    to.first = nullptr;
    to.second = nullptr;

    scrub_stack();
    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(g_destroyed.load() == 0);
    CHECK(h->vec_int[0].first->id == 1 && h->vec_int[0].second->id == 2);
    CHECK(h->vec_ptr[0].first->id == 3 && h->vec_ptr[0].second->id == 4);
    CHECK(h->opt_ptr->first->id == 5 && h->opt_ptr->second->id == 6);
}

// 2. Deeply nested containers.
[[gnu::noinline]] void test_nested_containers(gruagach::Collector& gc) {
    g_destroyed = 0;
    auto* volatile nc = GC_NEW(NestedContainers);

    {
        auto* n1 = GC_NEW(Node, 10);
        auto* n2 = GC_NEW(Node, 20);
        nc->vv.push_back({GC_PTR(Node)(n1), GC_PTR(Node)(n2)});
        nc->ov = std::vector<GC_PTR(Node)>{GC_PTR(Node)(GC_NEW(Node, 30))};
        nc->vo.push_back(std::optional<GC_PTR(Node)>(GC_PTR(Node)(GC_NEW(Node, 40))));
        nc->vo.push_back(std::nullopt);
        nc->va.push_back({GC_PTR(Node)(GC_NEW(Node, 50)), GC_PTR(Node)(GC_NEW(Node, 60))});
        nc->oo = std::optional<std::optional<GC_PTR(Node)>>(GC_PTR(Node)(GC_NEW(Node, 70)));
    }

    scrub_stack();
    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(nc->vv[0][0]->id == 10 && nc->vv[0][1]->id == 20);
    CHECK((*nc->ov)[0]->id == 30);
    CHECK((*nc->vo[0])->id == 40);
    CHECK(nc->va[0][0]->id == 50 && nc->va[0][1]->id == 60);
    CHECK((**nc->oo)->id == 70);
}

// 3. Adversarial re-entrant destructor calling collect / collect_async / process_deletes.
[[gnu::noinline]] void alloc_evil_dtor() {
    auto* e = GC_NEW(EvilDtor, 0);
    (void)e;
}

// 4. Poisoned & out-of-bounds boundary pointers.
[[gnu::noinline]] void setup_boundary_victim(PoisonHolder* ph) {
    auto* victim = GC_NEW(Node, 999);
    ph->p6 = reinterpret_cast<std::byte*>(victim) - 1;
    ph->p7 = reinterpret_cast<std::byte*>(victim) + sizeof(Node);
}

[[gnu::noinline]] void test_poisoned_and_boundary_ptrs(gruagach::Collector& gc) {
    g_destroyed = 0;
    int stack_var = 123;
    void* heap_mem = std::malloc(64);
    auto* volatile ph = GC_NEW(PoisonHolder);
    ph->p1 = reinterpret_cast<void*>(std::uintptr_t{1});
    ph->p2 = reinterpret_cast<void*>(std::uintptr_t{0xDEADBEEF});
    ph->p3 = reinterpret_cast<void*>(~std::uintptr_t{0});
    ph->p4 = &stack_var;
    ph->p5 = heap_mem;

    // Store one-before-start and one-past-end pointers to a dead Node from a
    // separate frame so no -O0 temporary of victim remains in this frame.
    setup_boundary_victim(ph);

    scrub_stack();
    auto st = gc.collect();
    // Victim MUST be collected despite p6/p7 pointing to its exact boundaries!
    CHECK(st.collected_objects == 1);
    CHECK(g_destroyed.load() == 1);
    std::free(heap_mem);
}

// 5. Packed unaligned pointer field.
[[gnu::noinline]] void test_packed_unaligned_ptr(gruagach::Collector& gc) {
    g_destroyed = 0;
    auto* volatile pk = GC_NEW(PackedHolder);
    pk->ptr = GC_NEW(Node, 321);
    scrub_stack();

    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(pk->ptr->id == 321);
}

// 6. CoW mutation storm during collect_async().
[[gnu::noinline]] void test_cow_mutation_storm(gruagach::Collector& gc) {
    constexpr int kCount = 4000;
    std::vector<CowNode*> nodes;
    nodes.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        nodes.push_back(GC_NEW(CowNode, i));
    }
    for (int i = 0; i < kCount; ++i) {
        nodes[static_cast<std::size_t>(i)]->next = nodes[static_cast<std::size_t>((i + 1) % kCount)];
    }

    const bool started = gc.collect_async();
    // Heavily mutate graphs & allocate 4,000 brand-new post-fork nodes while child traces.
    std::vector<CowNode*> post_fork;
    post_fork.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        auto* n = nodes[static_cast<std::size_t>(i)];
        n->next = nodes[static_cast<std::size_t>((i * 7 + 3) % kCount)];
        if ((i % 4) == 0) {
            n->edges.push_back(nodes[static_cast<std::size_t>((i + 13) % kCount)]);
        } else if (!n->edges.empty()) {
            n->edges.clear();
        }
        post_fork.push_back(GC_NEW(CowNode, 10000 + i));
    }

    if (started) {
        gc.wait_for_collection();
        gc.process_deletes();
    }

    // Post-fork objects MUST remain completely untouched (none prematurely freed).
    for (int i = 0; i < kCount; ++i) {
        CHECK(post_fork[static_cast<std::size_t>(i)]->id == 10000 + i);
    }
}

// 7. 6-thread GC chaos test.
void test_six_thread_chaos(gruagach::Collector& gc) {
    g_corruptions = 0;
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;

    for (int t = 0; t < 6; ++t) {
        workers.emplace_back([&, t]() {
            gruagach::GcRoot<Node> root(GC_NEW(Node, t * 100));
            Node* chain = root.get();
            for (int i = 1; i < 8; ++i) {
                auto* n = GC_NEW(Node, t * 100 + i);
                n->next = chain;
                chain = n;
                root = chain;
            }

            for (int iter = 0; iter < 12; ++iter) {
                for (int g = 0; g < 16; ++g) {
                    auto* trash = GC_NEW(Node, -g);
                    trash->self = trash;
                }
                for (Node* cur = root.get(); cur != nullptr; cur = cur->next) {
                    if (cur->canary != Node::kLive) {
                        g_corruptions.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (t == 0 && (iter % 3 == 0)) {
                    (void)gc.collect();
                } else if (t == 1 && (iter % 3 == 0)) {
                    if (gc.collect_async()) {
                        gc.wait_for_collection();
                        (void)gc.process_deletes();
                    }
                } else if (t == 2 && (iter % 4 == 0)) {
                    std::thread ephemeral([]() {
                        auto* n = GC_NEW(Node, 4242);
                        (void)n;
                    });
                    ephemeral.join();
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });
    }

    for (auto& th : workers) {
        th.join();
    }
    stop.store(true, std::memory_order_release);
    gc.wait_for_collection();
    gc.collect();
    CHECK(g_corruptions.load() == 0);
    CHECK(g_wrong_pid.load() == 0);
}

// 8. Self-cycles & 1-byte empty structs.
[[gnu::noinline]] void alloc_self_cycle_and_empties() {
    auto* n = GC_NEW(Node, 77);
    n->self = n;
    n->next = n;
    auto* e1 = GC_NEW(Empty);
    auto* e2 = GC_NEW(EmptyCrtp);
    CHECK(e2->gc_descriptor().ptr_offset_count == 0);
    (void)e1;
    (void)e2;
}

// 9. > 64 simultaneous SlabAllocator instances (exercises kInvalidSlot fallback paths).
void test_allocator_slot_overflow_fallback() {
    constexpr std::size_t kCount = 70;
    std::vector<std::unique_ptr<gruagach::SlabAllocator>> allocs;
    allocs.reserve(kCount);
    const auto& desc = gruagach::untyped_descriptor();

    for (std::size_t i = 0; i < kCount; ++i) {
        allocs.push_back(std::make_unique<gruagach::SlabAllocator>());
        auto* h1 = allocs.back()->allocate(64, 16, &desc);
        auto* h2 = allocs.back()->allocate(64, 16, &desc);
        CHECK(h1 != nullptr && h2 != nullptr);
        allocs.back()->deallocate(h1);
        allocs.back()->deallocate(h2);
        allocs.back()->flush_thread_cache();
        CHECK(allocs.back()->alloc_count() == 0);
    }
}

}  // namespace

int main() {
    g_main_pid = gruagach::current_process_id();
    auto& gc = gruagach::Collector::instance();

    // 1. Misleading .get() method trap
    test_tricky_get_trap(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 7);
        CHECK(g_destroyed.load() == 6);
    }

    // 2. Deeply nested containers
    test_nested_containers(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 8);
        CHECK(g_destroyed.load() == 7);
    }

    // 3. Adversarial re-entrant destructor (must not deadlock)
    g_destroyed = 0;
    g_evil_runs = 0;
    alloc_evil_dtor();
    scrub_stack();
    gc.collect();
    gc.collect();
    CHECK(g_evil_runs.load() == 1);
    CHECK(g_destroyed.load() >= 1);

    // 4. Poisoned & boundary pointers
    test_poisoned_and_boundary_ptrs(gc);
    scrub_stack();
    gc.collect();

    // 5. Packed unaligned pointer field
    test_packed_unaligned_ptr(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 2);
        CHECK(g_destroyed.load() == 1);
    }

    // 6. CoW mutation storm during collect_async()
    test_cow_mutation_storm(gc);
    scrub_stack();
    gc.collect();

    // 7. 6-thread GC chaos test
    test_six_thread_chaos(gc);

    // 8. Self-cycles & empty structs
    g_destroyed = 0;
    alloc_self_cycle_and_empties();
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 3);
        CHECK(g_destroyed.load() == 1);
    }

    // 9. > 64 simultaneous SlabAllocator instances (kInvalidSlot fallback)
    test_allocator_slot_overflow_fallback();

    CHECK(g_wrong_pid.load() == 0);
    std::printf("test_gc_adversarial PASSED\n");
    return 0;
}
