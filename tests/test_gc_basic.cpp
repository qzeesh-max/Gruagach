#include "gruagach/gruagach.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <stdexcept>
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
std::atomic<int> g_destroyed_count{0};
std::atomic<int> g_wrong_pid_destructors{0};
std::atomic<int> g_last_destroyed_id{0};

struct TrackedObj {
    int id = 0;
    std::uint64_t magic = 0xCAFEBABE12345678ULL;

    explicit TrackedObj(int i) : id(i) {}
    ~TrackedObj() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_destructors.fetch_add(1, std::memory_order_relaxed);
        }
        g_last_destroyed_id.store(id, std::memory_order_relaxed);
        g_destroyed_count.fetch_add(1, std::memory_order_relaxed);
    }
};

struct PrecisionNode {
    int id = 0;
    GC_MANAGED PrecisionNode* managed_child = nullptr;
    PrecisionNode* raw_child = nullptr;  // Intentionally NOT annotated!

    explicit PrecisionNode(int i) : id(i) {}
    ~PrecisionNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_destructors.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed_count.fetch_add(1, std::memory_order_relaxed);
    }
};

struct GraphNode {
    int id = 0;
    GC_PTR(GraphNode) next;
    GC_MANAGED std::atomic<GraphNode*> atomic_peer{nullptr};
    GC_MANAGED std::vector<GraphNode*> raw_children;
    std::vector<GC_PTR(GraphNode)> smart_children;
    std::optional<GC_PTR(GraphNode)> opt_child;
    int padding[4]{};

    explicit GraphNode(int i) : id(i) {}
    ~GraphNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_destructors.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed_count.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ThrowingObj {
    bool should_throw = false;
    explicit ThrowingObj(bool t) : should_throw(t) {
        if (should_throw) {
            throw std::runtime_error("boom");
        }
    }
    ~ThrowingObj() {
        g_destroyed_count.fetch_add(1, std::memory_order_relaxed);
    }
};

struct alignas(64) AlignedObj {
    std::uint64_t data[8]{};
    explicit AlignedObj(std::uint64_t v) { data[0] = v; }
    ~AlignedObj() {
        g_destroyed_count.fetch_add(1, std::memory_order_relaxed);
    }
};

struct LargeObj {
    std::byte buf[40 * 1024]{};
    explicit LargeObj(std::byte fill) { buf[0] = fill; }
    ~LargeObj() {
        g_destroyed_count.fetch_add(1, std::memory_order_relaxed);
    }
};

struct CrtpNode : gruagach::Collectable {
    int id = 0;
    GC_PTR(CrtpNode) child;
    explicit CrtpNode(int i) : id(i) {}
    ~CrtpNode() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid_destructors.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed_count.fetch_add(1, std::memory_order_relaxed);
    }
};

static GraphNode* g_global_root = nullptr;

// Overwrite unused stack space below the current frame to avoid stale dead
// stack-slot retention during deterministic unit tests.
#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
#if defined(__aarch64__)
    // Clear caller-saved integer registers so stale GC pointers from prior calls
    // are not spilled into the collector's own stack frame under -O3.
    asm volatile(
        "mov x1, xzr\n"
        "mov x2, xzr\n"
        "mov x3, xzr\n"
        "mov x4, xzr\n"
        "mov x5, xzr\n"
        "mov x6, xzr\n"
        "mov x7, xzr\n"
        "mov x8, xzr\n"
        "mov x9, xzr\n"
        "mov x10, xzr\n"
        "mov x11, xzr\n"
        "mov x12, xzr\n"
        "mov x13, xzr\n"
        "mov x14, xzr\n"
        "mov x15, xzr\n"
        "mov x16, xzr\n"
        "mov x17, xzr\n"
        :
        :
        : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
          "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
#endif
}

[[gnu::noinline]] void alloc_garbage_tracked(int count) {
    for (int i = 0; i < count; ++i) {
        auto* p = GC_NEW(TrackedObj, 1000 + i);
        CHECK(p->magic == 0xCAFEBABE12345678ULL);
    }
}

[[gnu::noinline]] void alloc_cycle() {
    auto* a = GC_NEW(GraphNode, 1);
    auto* b = GC_NEW(GraphNode, 2);
    auto* c = GC_NEW(GraphNode, 3);
    a->next = b;
    b->next = c;
    c->next = a;
}

[[gnu::noinline]] PrecisionNode* make_precision_root() {
    auto* root = GC_NEW(PrecisionNode, 10);
    root->managed_child = GC_NEW(PrecisionNode, 20);
    root->raw_child = GC_NEW(PrecisionNode, 30);
    return root;
}

[[gnu::noinline]] GraphNode* make_rich_graph() {
    auto* root = GC_NEW(GraphNode, 100);
    auto* c1 = GC_NEW(GraphNode, 101);
    auto* c2 = GC_NEW(GraphNode, 102);
    auto* c3 = GC_NEW(GraphNode, 103);
    auto* c4 = GC_NEW(GraphNode, 104);
    root->raw_children.push_back(c1);
    root->smart_children.emplace_back(c2);
    root->opt_child = GC_PTR(GraphNode)(c3);
    root->atomic_peer.store(c4, std::memory_order_release);
    return root;
}

[[gnu::noinline]] std::uint64_t* make_interior_ptr() {
    auto* obj = GC_NEW(TrackedObj, 777);
    return &obj->magic;
}

[[gnu::noinline]] void throw_in_ctor() {
    bool threw = false;
    try {
        (void)GC_NEW(ThrowingObj, true);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

[[gnu::noinline]] void alloc_aligned_and_large() {
    auto* al = GC_NEW(AlignedObj, 42);
    CHECK(reinterpret_cast<std::uintptr_t>(al) % 64 == 0);
    auto* lg = GC_NEW(LargeObj, std::byte{0x5A});
    CHECK(lg->buf[0] == std::byte{0x5A});
}

[[gnu::noinline]] void alloc_crtp_pair() {
    auto* parent = GC_NEW(CrtpNode, 1);
    parent->child = GC_NEW(CrtpNode, 2);
    CHECK(parent->gc_descriptor().ptr_offset_count == 1);
    CHECK(parent->gc_type_name() != nullptr);
    CHECK(parent->gc_ptr().get() == parent);
    auto* clone = parent->gc_clone();
    (void)clone;
}

[[gnu::noinline]] void test_stack_root_phase(gruagach::Collector& gc) {
    g_destroyed_count = 0;
    TrackedObj* volatile live = GC_NEW(TrackedObj, 42);
    alloc_garbage_tracked(5);
    scrub_stack();

    auto stats = gc.collect();
    CHECK(live->id == 42 && live->magic == 0xCAFEBABE12345678ULL);
    CHECK(g_destroyed_count.load() == 5);
    CHECK(stats.collected_objects == 5);
    CHECK(g_wrong_pid_destructors.load() == 0);
}

[[gnu::noinline]] void test_precision_phase(gruagach::Collector& gc) {
    g_destroyed_count = 0;
    PrecisionNode* volatile root = make_precision_root();
    scrub_stack();

    auto stats = gc.collect();
    CHECK(stats.collected_objects == 1);
    CHECK(g_destroyed_count.load() == 1);
    CHECK(root->id == 10);
    CHECK(root->managed_child->id == 20);
    root->raw_child = nullptr;
}

[[gnu::noinline]] void test_rich_graph_phase(gruagach::Collector& gc) {
    g_destroyed_count = 0;
    GraphNode* volatile root = make_rich_graph();
    scrub_stack();

    auto stats = gc.collect();
    CHECK(stats.collected_objects == 0);
    CHECK(root->raw_children[0]->id == 101);
    CHECK(root->smart_children[0]->id == 102);
    CHECK((*root->opt_child)->id == 103);
    CHECK(root->atomic_peer.load()->id == 104);
}

[[gnu::noinline]] void test_interior_ptr_phase(gruagach::Collector& gc) {
    g_destroyed_count = 0;
    std::uint64_t* volatile interior = make_interior_ptr();
    scrub_stack();

    auto stats = gc.collect();
    CHECK(stats.collected_objects == 0);
    CHECK(*interior == 0xCAFEBABE12345678ULL);
}

[[gnu::noinline]] void alloc_global_root() {
    g_global_root = GC_NEW(GraphNode, 200);
}

[[gnu::noinline]] void test_explicit_root_phase(gruagach::Collector& gc) {
    g_destroyed_count = 0;
    gruagach::GcRoot<TrackedObj> explicit_root(GC_NEW(TrackedObj, 300));
    scrub_stack();
    gc.collect();
    CHECK(g_destroyed_count.load() == 0);
    CHECK(explicit_root->id == 300);
}

}  // namespace

int main() {
    g_main_pid = gruagach::current_process_id();
    auto& gc = gruagach::Collector::instance();

    // 1. Stack root survival & garbage collection on main process.
    test_stack_root_phase(gc);
    scrub_stack();
    gc.collect();
    CHECK(g_destroyed_count.load() == 6);

    // 2. Cyclic graph collection (2-node and 3-node cycle).
    {
        g_destroyed_count = 0;
        alloc_cycle();
        scrub_stack();

        auto stats = gc.collect();
        CHECK(stats.collected_objects == 3);
        CHECK(g_destroyed_count.load() == 3);
        CHECK(g_wrong_pid_destructors.load() == 0);
    }

    // 3. Reflection precision: managed_child survives, raw_child is collected!
    test_precision_phase(gc);
    scrub_stack();
    gc.collect();
    CHECK(g_destroyed_count.load() == 3);

    // 4. Container/optional/atomic reachability via reflection.
    test_rich_graph_phase(gc);
    scrub_stack();
    gc.collect();
    CHECK(g_destroyed_count.load() == 5);

    // 5. Interior pointer root survival.
    test_interior_ptr_phase(gc);
    scrub_stack();
    gc.collect();
    CHECK(g_destroyed_count.load() == 1);

    // 6. Global root survival and explicit GcRoot<T>.
    {
        g_destroyed_count = 0;
        alloc_global_root();
        scrub_stack();
        gc.collect();
        CHECK(g_destroyed_count.load() == 0);
        CHECK(g_global_root->id == 200);
        g_global_root = nullptr;
        scrub_stack();
        gc.collect();
        CHECK(g_destroyed_count.load() == 1);

        test_explicit_root_phase(gc);
        scrub_stack();
        gc.collect();
        CHECK(g_destroyed_count.load() == 1);
    }

    // 7. Constructor exception safety: destructor must NOT run.
    {
        g_destroyed_count = 0;
        throw_in_ctor();
        scrub_stack();
        gc.collect();
        CHECK(g_destroyed_count.load() == 0);
    }

    // 8. Over-aligned (64-byte) and large (> 32 KB) allocations.
    {
        g_destroyed_count = 0;
        alloc_aligned_and_large();
        scrub_stack();
        auto stats = gc.collect();
        CHECK(stats.collected_objects == 2);
        CHECK(g_destroyed_count.load() == 2);
    }

    // 9. Deducing-this Collectable mixin with GC_NEW and gc_clone.
    {
        g_destroyed_count = 0;
        alloc_crtp_pair();
        scrub_stack();
        auto stats = gc.collect();
        CHECK(stats.collected_objects == 3);
        CHECK(g_destroyed_count.load() == 3);
    }

    // 10. Async cycle: dead objects queue on pending_deletes_ until main process calls process_deletes().
    {
        g_destroyed_count = 0;
        alloc_garbage_tracked(8);
        scrub_stack();

        const bool started = gc.collect_async();
        CHECK(started);
        gc.wait_for_collection();

        CHECK(gc.pending_delete_count() == 8);
        CHECK(g_destroyed_count.load() == 0);

        const std::size_t deleted = gc.process_deletes();
        CHECK(deleted == 8);
        CHECK(gc.pending_delete_count() == 0);
        CHECK(g_destroyed_count.load() == 8);
        CHECK(g_wrong_pid_destructors.load() == 0);
    }

    std::printf("test_gc_basic PASSED\n");
    return 0;
}
