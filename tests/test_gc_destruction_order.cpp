#include "gruagach/gruagach.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

std::vector<std::string> g_log;
int g_order_violations = 0;
int g_reentrant_runs = 0;

void reset_log() {
    g_log.clear();
    g_order_violations = 0;
    g_reentrant_runs = 0;
}

int index_of(const std::string& name) {
    for (std::size_t i = 0; i < g_log.size(); ++i) {
        if (g_log[i] == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
}

struct DepNode : gruagach::Collectable {
    std::string name;
    bool alive = true;
    int* heap_data = nullptr;
    GC_PTR(DepNode) next;
    GC_MANAGED std::vector<DepNode*> vec_deps;
    GC_MANAGED std::optional<DepNode*> opt_dep;
    GC_MANAGED std::atomic<DepNode*> atomic_dep{nullptr};

    explicit DepNode(std::string n) : name(std::move(n)) {
        heap_data = new int[32]{};
        heap_data[0] = 0x123456;
    }

    void check_dep(const DepNode* target) {
        if (target == nullptr) {
            return;
        }
        if (!target->alive || target->heap_data == nullptr || target->heap_data[0] != 0x123456) {
            ++g_order_violations;
        }
    }

    ~DepNode() {
        check_dep(next.get());
        for (const DepNode* d : vec_deps) {
            check_dep(d);
        }
        if (opt_dep.has_value()) {
            check_dep(*opt_dep);
        }
        check_dep(atomic_dep.load(std::memory_order_relaxed));

        g_log.push_back(name);
        alive = false;
        delete[] heap_data;
        heap_data = nullptr;
    }
};

struct CycleNode : gruagach::Collectable {
    std::string name;
    bool alive = true;
    bool check_peer_alive = false;
    GC_PTR(CycleNode) peer;
    GC_PTR(DepNode) downstream;

    explicit CycleNode(std::string n, bool chk = false)
        : name(std::move(n)), check_peer_alive(chk) {}

    ~CycleNode() {
        if (downstream != nullptr &&
            (!downstream->alive || downstream->heap_data == nullptr ||
             downstream->heap_data[0] != 0x123456)) {
            ++g_order_violations;
        }
        if (check_peer_alive && peer != nullptr && !peer->alive) {
            ++g_order_violations;
        }
        g_log.push_back(name);
        alive = false;
    }
};

struct MiBase1 {
    int pad1 = 1;
    virtual ~MiBase1() = default;
};

struct MiBase2 {
    int pad2 = 2;
    bool alive = true;
    virtual ~MiBase2() = default;
};

struct MiDerived : MiBase1, MiBase2 {
    std::string name;
    explicit MiDerived(std::string n) : name(std::move(n)) {}
    ~MiDerived() override {
        g_log.push_back(name);
        alive = false;
    }
};

struct MiHolder {
    std::string name;
    GC_MANAGED MiBase2* sub = nullptr;
    explicit MiHolder(std::string n) : name(std::move(n)) {}
    ~MiHolder() {
        if (sub != nullptr && !sub->alive) {
            ++g_order_violations;
        }
        g_log.push_back(name);
    }
};

struct LargeBuf : gruagach::Collectable {
    std::string name;
    std::byte data[48 * 1024]{};
    GC_PTR(LargeBuf) peer;

    explicit LargeBuf(std::string n, std::byte fill) : name(std::move(n)) {
        std::memset(data, static_cast<int>(fill), sizeof(data));
    }

    bool verify_canary(std::byte fill) const {
        return data[0] == fill && data[sizeof(data) / 2] == fill &&
               data[sizeof(data) - 1] == fill;
    }

    ~LargeBuf() {
        // Two-phase destruction keeps peer's 48 KB mapping valid throughout Phase 1.
        if (peer != nullptr) {
            const std::byte expected = (name == "LargeA") ? std::byte{0xBB} : std::byte{0xAA};
            if (!peer->verify_canary(expected)) {
                ++g_order_violations;
            }
        }
        g_log.push_back(name);
    }
};

struct LargeParent : gruagach::Collectable {
    std::string name;
    GC_PTR(LargeBuf) child;
    std::byte expected_fill{};

    LargeParent(std::string n, LargeBuf* c, std::byte f)
        : name(std::move(n)), child(c), expected_fill(f) {}

    ~LargeParent() {
        if (child == nullptr || !child->verify_canary(expected_fill)) {
            ++g_order_violations;
        }
        g_log.push_back(name);
    }
};

struct DeepNode {
    int id = 0;
    bool alive = true;
    GC_PTR(DeepNode) next;

    explicit DeepNode(int v) : id(v) {}
    ~DeepNode() {
        if (next != nullptr && !next->alive) {
            ++g_order_violations;
        }
        alive = false;
        g_log.push_back(std::to_string(id));
    }
};

struct ReentrantDep {
    int depth = 0;
    GC_PTR(DepNode) child;

    ReentrantDep(int d, DepNode* c) : depth(d), child(c) {}
    ~ReentrantDep() {
        ++g_reentrant_runs;
        if (child != nullptr && !child->alive) {
            ++g_order_violations;
        }
        if (depth == 0) {
            auto& gc = gruagach::Collector::instance();
            auto* spawned = GC_NEW(DepNode, "spawned");
            (void)spawned;
            (void)gc.process_deletes();
            (void)gc.collect();
        }
        g_log.push_back("reentrant");
    }
};

struct LeafPod {
    std::uint64_t a = 1;
    std::uint64_t b = 2;
    ~LeafPod() { g_log.push_back("leaf"); }
};

[[gnu::noinline]] void make_linear_chain() {
    auto* d = GC_NEW(DepNode, "D");
    auto* c = GC_NEW(DepNode, "C");
    auto* b = GC_NEW(DepNode, "B");
    auto* a = GC_NEW(DepNode, "A");
    a->next = b;
    b->next = c;
    c->next = d;
}

[[gnu::noinline]] void make_diamond_dag() {
    auto* leaf = GC_NEW(DepNode, "Leaf");
    auto* left = GC_NEW(DepNode, "Left");
    auto* right = GC_NEW(DepNode, "Right");
    auto* root = GC_NEW(DepNode, "Root");
    left->next = leaf;
    right->next = leaf;
    root->vec_deps.push_back(left);
    root->opt_dep = right;
}

[[gnu::noinline]] void make_all_edge_types_and_mi() {
    auto* target_a = GC_NEW(DepNode, "TargetAtomic");
    auto* target_v = GC_NEW(DepNode, "TargetVec");
    auto* target_o = GC_NEW(DepNode, "TargetOpt");
    auto* hub = GC_NEW(DepNode, "Hub");
    hub->atomic_dep.store(target_a, std::memory_order_relaxed);
    hub->vec_deps.push_back(target_v);
    hub->opt_dep = target_o;

    auto* derived = GC_NEW(MiDerived, "MiDerived");
    auto* holder = GC_NEW(MiHolder, "MiHolder");
    holder->sub = static_cast<MiBase2*>(derived);
}

[[gnu::noinline]] void make_upstream_cycle_downstream(gruagach::Collector& gc) {
    // Allocate CycleA on an older birth_cycle than CycleB.
    gruagach::GcRoot<CycleNode> a_root(GC_NEW(CycleNode, "CycleA", false));
    (void)gc.collect();

    auto* b = GC_NEW(CycleNode, "CycleB", true);
    auto* downstream = GC_NEW(DepNode, "Downstream");
    auto* upstream = GC_NEW(CycleNode, "Upstream", false);

    a_root->peer = b;
    b->peer = a_root.get();
    a_root->downstream = downstream;
    b->downstream = downstream;
    upstream->peer = a_root.get();
    a_root = nullptr;
}

[[gnu::noinline]] void make_large_two_phase() {
    auto* res = GC_NEW(LargeBuf, "LargeRes", std::byte{0x55});
    auto* parent = GC_NEW(LargeParent, "LargeParent", res, std::byte{0x55});
    (void)parent;

    auto* la = GC_NEW(LargeBuf, "LargeA", std::byte{0xAA});
    auto* lb = GC_NEW(LargeBuf, "LargeB", std::byte{0xBB});
    la->peer = lb;
    lb->peer = la;
}

[[gnu::noinline]] void make_deep_chain(int count) {
    DeepNode* prev = nullptr;
    for (int i = count - 1; i >= 0; --i) {
        auto* n = GC_NEW(DeepNode, i);
        n->next = prev;
        prev = n;
    }
}

[[gnu::noinline]] void make_reentrant_dep() {
    auto* c = GC_NEW(DepNode, "ReentrantChild");
    auto* r = GC_NEW(ReentrantDep, 0, c);
    (void)r;
}

[[gnu::noinline]] void make_leaves(int count) {
    for (int i = 0; i < count; ++i) {
        auto* p = GC_NEW(LeafPod);
        (void)p;
    }
}

}  // namespace

int main() {
    auto& gc = gruagach::Collector::instance();
    CHECK(gc.config().ordered_destruction == true);

    // 1. Linear chain: A -> B -> C -> D
    reset_log();
    make_linear_chain();
    scrub_stack();
    (void)gc.collect();
    CHECK(g_order_violations == 0);
    CHECK(index_of("A") >= 0 && index_of("A") < index_of("B"));
    CHECK(index_of("B") < index_of("C"));
    CHECK(index_of("C") < index_of("D"));

    // 2. Diamond DAG: Root -> Left/Right -> Leaf
    reset_log();
    make_diamond_dag();
    scrub_stack();
    (void)gc.collect();
    CHECK(g_order_violations == 0);
    CHECK(index_of("Root") < index_of("Left"));
    CHECK(index_of("Root") < index_of("Right"));
    CHECK(index_of("Left") < index_of("Leaf"));
    CHECK(index_of("Right") < index_of("Leaf"));

    // 3. All reflected edge kinds + multiple-inheritance interior pointer
    reset_log();
    make_all_edge_types_and_mi();
    scrub_stack();
    (void)gc.collect();
    CHECK(g_order_violations == 0);
    CHECK(index_of("Hub") < index_of("TargetAtomic"));
    CHECK(index_of("Hub") < index_of("TargetVec"));
    CHECK(index_of("Hub") < index_of("TargetOpt"));
    CHECK(index_of("MiHolder") < index_of("MiDerived"));

    // 4. Upstream -> (CycleA [older] <-> CycleB [younger]) -> Downstream
    reset_log();
    make_upstream_cycle_downstream(gc);
    scrub_stack();
    (void)gc.collect();
    CHECK(g_order_violations == 0);
    CHECK(index_of("Upstream") < index_of("CycleB"));
    CHECK(index_of("CycleB") < index_of("CycleA"));
    CHECK(index_of("CycleA") < index_of("Downstream"));

    // 5. Two-phase safety for large (> 16 KB) direct-mapped objects & mutual cycle
    reset_log();
    make_large_two_phase();
    scrub_stack();
    (void)gc.collect();
    if (index_of("LargeRes") < 0) {
        // Under -O0 conservative scanning a 48 KB span may remain pinned; drain
        // deterministically to ensure both phases and ordering are exercised.
        (void)gc.drain_all();
    }
    CHECK(g_order_violations == 0);
    CHECK(index_of("LargeParent") >= 0 && index_of("LargeRes") >= 0);
    CHECK(index_of("LargeParent") < index_of("LargeRes"));
    CHECK(index_of("LargeA") >= 0 && index_of("LargeB") >= 0);

    // 6. Deep 2,000-node chain (iterative Tarjan: zero stack overflow)
    reset_log();
    make_deep_chain(2000);
    scrub_stack();
    (void)gc.collect();
    CHECK(g_order_violations == 0);
    CHECK(g_log.size() == 2000);
    for (int i = 0; i < 2000; ++i) {
        CHECK(g_log[static_cast<std::size_t>(i)] == std::to_string(i));
    }

    // 7. Re-entrant destructor during topological destruction
    reset_log();
    make_reentrant_dep();
    scrub_stack();
    (void)gc.collect();
    (void)gc.drain_all();
    CHECK(g_order_violations == 0);
    CHECK(g_reentrant_runs == 1);
    CHECK(index_of("reentrant") >= 0 && index_of("reentrant") < index_of("ReentrantChild"));

    // 8. Async collection preserves topological order
    reset_log();
    make_linear_chain();
    scrub_stack();
    CHECK(gc.collect_async());
    gc.wait_for_collection();
    CHECK(gc.process_deletes() == 4);
    CHECK(g_order_violations == 0);
    CHECK(index_of("A") < index_of("B"));
    CHECK(index_of("B") < index_of("C"));
    CHECK(index_of("C") < index_of("D"));

    // 9. Full heap drain preserves topological order & deterministic cycle breaking
    reset_log();
    make_upstream_cycle_downstream(gc);
    make_linear_chain();
    scrub_stack();
    const std::size_t drained = gc.drain_all();
    CHECK(drained == 8);
    CHECK(g_order_violations == 0);
    CHECK(index_of("A") < index_of("B"));
    CHECK(index_of("B") < index_of("C"));
    CHECK(index_of("C") < index_of("D"));
    CHECK(index_of("Upstream") < index_of("CycleB"));
    CHECK(index_of("CycleB") < index_of("CycleA"));
    CHECK(index_of("CycleA") < index_of("Downstream"));

    // 10. Leaf-only fast path (zero edges)
    reset_log();
    make_leaves(1000);
    scrub_stack();
    (void)gc.collect();
    CHECK(g_log.size() == 1000);
    CHECK(gc.live_object_count() == 0);

    // 11. Bounded incremental delete dispatch preserves off-thread topological order
    //     AND keeps mutual cycle SCCs atomic across chunk boundaries.
    reset_log();
    make_upstream_cycle_downstream(gc);
    scrub_stack();
    CHECK(gc.collect_async());
    gc.wait_for_collection();
    CHECK(gc.pending_delete_count() == 4);

    const std::size_t c1 = gc.process_deletes_bounded(1);
    CHECK(c1 == 1);
    CHECK(g_log.size() == 1 && g_log[0] == "Upstream");

    const std::size_t c2 = gc.process_deletes_bounded(1);
    CHECK(c2 == 2);  // Must atomically include BOTH CycleB and CycleA
    CHECK(g_log.size() == 3 && g_log[1] == "CycleB" && g_log[2] == "CycleA");

    const std::size_t c3 = gc.process_deletes_bounded(1);
    CHECK(c3 == 1);
    CHECK(g_log.size() == 4 && g_log[3] == "Downstream");
    CHECK(g_order_violations == 0);
    CHECK(gc.pending_delete_count() == 0);

    // 12. Multiple queued async cycles before process_deletes() preserve order for both.
    // Run make_upstream_cycle_downstream() first since it internally calls collect()
    // to separate CycleA and CycleB birth_cycle values.
    reset_log();
    make_upstream_cycle_downstream(gc);
    scrub_stack();
    CHECK(gc.collect_async());
    gc.wait_for_collection();
    CHECK(gc.pending_delete_count() == 4);

    make_linear_chain();
    scrub_stack();
    CHECK(gc.collect_async());
    gc.wait_for_collection();
    CHECK(gc.pending_delete_count() == 8);

    CHECK(gc.process_deletes() == 8);
    CHECK(g_order_violations == 0);
    CHECK(index_of("A") >= 0 && index_of("A") < index_of("B"));
    CHECK(index_of("B") < index_of("C"));
    CHECK(index_of("C") < index_of("D"));
    CHECK(index_of("Upstream") >= 0 && index_of("Upstream") < index_of("CycleB"));
    CHECK(index_of("CycleB") < index_of("CycleA"));
    CHECK(index_of("CycleA") < index_of("Downstream"));

    std::printf("test_gc_destruction_order: ALL PASSED\n");
    return 0;
}
