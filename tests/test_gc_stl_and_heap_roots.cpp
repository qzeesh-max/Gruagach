#include "gruagach/gruagach.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <forward_list>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <stack>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if __has_include(<flat_map>)
#include <flat_map>
#define GRUAGACH_HAS_FLAT_MAP 1
#else
#define GRUAGACH_HAS_FLAT_MAP 0
#endif

#if __has_include(<flat_set>)
#include <flat_set>
#define GRUAGACH_HAS_FLAT_SET 1
#else
#define GRUAGACH_HAS_FLAT_SET 0
#endif

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

constexpr std::uint64_t kLiveCanary = 0x571C0FFEE2026ULL;
constexpr std::uint64_t kDeadCanary = 0xDEAD571571DEADULL;

std::atomic<std::size_t> g_destroyed{0};
std::atomic<std::size_t> g_corruptions{0};
std::vector<int> g_dtor_order;

#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
#if defined(__aarch64__)
    asm volatile(
        "mov x1, xzr\nmov x2, xzr\nmov x3, xzr\nmov x4, xzr\n"
        "mov x5, xzr\nmov x6, xzr\nmov x7, xzr\nmov x8, xzr\n"
        "mov x9, xzr\nmov x10, xzr\nmov x11, xzr\nmov x12, xzr\n"
        "mov x13, xzr\nmov x14, xzr\nmov x15, xzr\nmov x16, xzr\n"
        "mov x17, xzr\n"
        : : : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
              "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
#elif defined(__x86_64__)
    asm volatile(
        "xor %%rax, %%rax\nxor %%rcx, %%rcx\nxor %%rdx, %%rdx\n"
        "xor %%rsi, %%rsi\nxor %%rdi, %%rdi\nxor %%r8, %%r8\n"
        "xor %%r9, %%r9\nxor %%r10, %%r10\nxor %%r11, %%r11\n"
        : : : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
#endif
}

struct Node {
    std::uint64_t canary = kLiveCanary;
    int id = 0;
    bool record_order = false;
    GC_PTR(Node) next = nullptr;

    explicit Node(int i = 0, bool rec = false) : id(i), record_order(rec) {}
    ~Node() {
        canary = kDeadCanary;
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
        if (record_order) {
            g_dtor_order.push_back(id);
        }
    }
};

struct PlainStlLeaf {
    std::string s;
    std::string_view sv;
    std::vector<int> v;
    std::deque<int> d;
    std::list<int> l;
    std::forward_list<int> fl;
    std::set<int> st;
    std::map<std::string, double> mp;
    std::unordered_set<int> us;
    std::unordered_map<std::string, int> um;
#if GRUAGACH_HAS_FLAT_MAP
    std::flat_map<int, int> fm;
#endif
#if GRUAGACH_HAS_FLAT_SET
    std::flat_set<int> fs;
#endif
    std::stack<int> stk;
    std::queue<int> q;
    std::priority_queue<int> pq;
    std::variant<int, double, std::string> var;
    std::tuple<int, double> tup;
    std::pair<int, std::string> pr;
    std::unique_ptr<int> up;
    std::shared_ptr<int> sp;
};

struct PairHolder {
    std::pair<int, GC_PTR(Node)> p{};
};

struct AllManagedStl {
    std::deque<GC_PTR(Node)> deq;
    std::list<GC_PTR(Node)> lst;
    std::forward_list<GC_PTR(Node)> flst;
    std::set<GC_PTR(Node)> ordered_set;
    std::multiset<GC_PTR(Node)> multi_set;
    std::map<int, GC_PTR(Node)> ordered_map;
    std::multimap<std::string, GC_PTR(Node)> multi_map;
    std::unordered_set<GC_PTR(Node)> hash_set;
    std::unordered_map<GC_PTR(Node), GC_PTR(Node)> hash_map_kv;
    std::unordered_multimap<int, GC_PTR(Node)> hash_multimap;
#if GRUAGACH_HAS_FLAT_MAP
    std::flat_map<int, GC_PTR(Node)> flat_mp;
#endif
#if GRUAGACH_HAS_FLAT_SET
    std::flat_set<GC_PTR(Node)> flat_st;
#endif
    std::stack<GC_PTR(Node)> stk;
    std::queue<GC_PTR(Node)> q;
    std::priority_queue<GC_PTR(Node)> pq;
    std::pair<int, GC_PTR(Node)> pr;
    std::tuple<int, GC_PTR(Node), std::vector<GC_PTR(Node)>> tup;
    std::variant<int, std::string, GC_PTR(Node), std::map<int, GC_PTR(Node)>> var1;
    std::variant<int, std::string, GC_PTR(Node), std::map<int, GC_PTR(Node)>> var2;

    // Annotated raw-pointer variants.
    GC_MANAGED std::map<int, Node*> raw_map;
    GC_MANAGED std::unordered_map<int, Node*> raw_umap;
    GC_MANAGED std::list<Node*> raw_list;
    GC_MANAGED std::deque<Node*> raw_deque;
    GC_MANAGED std::stack<Node*> raw_stack;
    GC_MANAGED std::pair<Node*, Node*> raw_pair{};
    GC_MANAGED std::tuple<int, Node*> raw_tuple{};
    GC_MANAGED std::variant<int, Node*> raw_variant{};

    // Unannotated raw pointer containers must remain ignored.
    std::map<int, int*> ignored_map;
    std::list<int*> ignored_list;
};

struct UnmanagedBridge {
    GC_PTR(Node) direct = nullptr;
    std::unordered_map<int, GC_PTR(Node)> map_edges;
    int* unrelated_raw = nullptr;
};

struct SmartPtrOwner {
    std::unique_ptr<UnmanagedBridge> ubridge;
    std::shared_ptr<UnmanagedBridge> sbridge;
};

struct StlCycleNode {
    int id = 0;
    std::unordered_map<int, GC_PTR(StlCycleNode)> umap;
    std::list<GC_PTR(StlCycleNode)> lst;
    std::deque<GC_PTR(StlCycleNode)> deq;
    std::variant<int, GC_PTR(StlCycleNode)> var;
    explicit StlCycleNode(int i = 0) : id(i) {}
    ~StlCycleNode() { g_destroyed.fetch_add(1, std::memory_order_relaxed); }
};

struct OrderedContainerOwner {
    int id = 0;
    std::unordered_map<int, GC_PTR(Node)> map;
    explicit OrderedContainerOwner(int i = 0) : id(i) {}
    ~OrderedContainerOwner() { g_dtor_order.push_back(id); }
};

struct RegularHeapHolder {
    gruagach::GcRoot<Node> root;
    explicit RegularHeapHolder(Node* n) : root(n) {}
};

struct RegularHeapRawHolder {
    Node* raw = nullptr;
    explicit RegularHeapRawHolder(Node* n) : raw(n) {}
};

// ---------------------------------------------------------------------------
// Test 1: Compile-Time Reflection & Zero-Overhead Leaf Pruning
// ---------------------------------------------------------------------------
void test_stl_compile_time_reflection_and_leaf_pruning() {
    const auto& leaf = gruagach::descriptor_of<PlainStlLeaf>();
    CHECK(leaf.is_leaf);
    CHECK(leaf.ptr_offset_count == 0);
    CHECK(leaf.dyn_field_count == 0);
    CHECK(!leaf.has_unbarriered_ptrs);

    // std::pair<int, GC_PTR(Node)> flattens directly into ptr_offsets (card-table fast path!).
    const auto& pair_d = gruagach::descriptor_of<PairHolder>();
    CHECK(!pair_d.is_leaf);
    CHECK(pair_d.ptr_offset_count == 1);
    CHECK(pair_d.dyn_field_count == 0);
    CHECK(!pair_d.has_unbarriered_ptrs);

    const auto& all_d = gruagach::descriptor_of<AllManagedStl>();
    CHECK(!all_d.is_leaf);
    CHECK(all_d.dyn_field_count > 0);
    CHECK(all_d.has_unbarriered_ptrs);

    const auto& sp_d = gruagach::descriptor_of<SmartPtrOwner>();
    CHECK(!sp_d.is_leaf);
    CHECK(sp_d.dyn_field_count == 2);

    std::printf("[PASS] test_stl_compile_time_reflection_and_leaf_pruning (all_dyn=%zu)\n",
                all_d.dyn_field_count);
}

// ---------------------------------------------------------------------------
// Test 2: All STL Containers Across Major GC, Minor GC, Cycles & Ordering
// ---------------------------------------------------------------------------
[[gnu::noinline]] void populate_all_stl(AllManagedStl* h, std::vector<int>& expected_ids) {
    int id = 100;
    auto mk = [&]() -> Node* {
        expected_ids.push_back(id);
        return GC_NEW(Node, id++);
    };

    h->deq.push_back(GC_PTR(Node)(mk()));
    h->lst.push_back(GC_PTR(Node)(mk()));
    h->flst.push_front(GC_PTR(Node)(mk()));
    h->ordered_set.insert(GC_PTR(Node)(mk()));
    h->multi_set.insert(GC_PTR(Node)(mk()));
    h->ordered_map.emplace(1, GC_PTR(Node)(mk()));
    h->multi_map.emplace("k", GC_PTR(Node)(mk()));
    h->hash_set.insert(GC_PTR(Node)(mk()));
    h->hash_map_kv.emplace(GC_PTR(Node)(mk()), GC_PTR(Node)(mk()));
    h->hash_multimap.emplace(7, GC_PTR(Node)(mk()));
#if GRUAGACH_HAS_FLAT_MAP
    h->flat_mp.emplace(3, GC_PTR(Node)(mk()));
#endif
#if GRUAGACH_HAS_FLAT_SET
    h->flat_st.insert(GC_PTR(Node)(mk()));
#endif
    h->stk.push(GC_PTR(Node)(mk()));
    h->q.push(GC_PTR(Node)(mk()));
    h->pq.push(GC_PTR(Node)(mk()));
    h->pr = {42, GC_PTR(Node)(mk())};
    h->tup = {1, GC_PTR(Node)(mk()), {GC_PTR(Node)(mk())}};
    h->var1 = GC_PTR(Node)(mk());
    std::map<int, GC_PTR(Node)> vmap;
    vmap.emplace(9, GC_PTR(Node)(mk()));
    h->var2 = std::move(vmap);

    h->raw_map.emplace(1, mk());
    h->raw_umap.emplace(2, mk());
    h->raw_list.push_back(mk());
    h->raw_deque.push_back(mk());
    h->raw_stack.push(mk());
    h->raw_pair = {mk(), mk()};
    h->raw_tuple = {5, mk()};
    h->raw_variant = mk();
}

void verify_all_stl_live(const AllManagedStl* h) {
    auto chk = [](const Node* n) {
        CHECK(n != nullptr && n->canary == kLiveCanary);
    };
    chk(h->deq.front().get());
    chk(h->lst.front().get());
    chk(h->flst.front().get());
    chk((*h->ordered_set.begin()).get());
    chk((*h->multi_set.begin()).get());
    chk(h->ordered_map.at(1).get());
    chk(h->multi_map.begin()->second.get());
    chk((*h->hash_set.begin()).get());
    chk(h->hash_map_kv.begin()->first.get());
    chk(h->hash_map_kv.begin()->second.get());
    chk(h->hash_multimap.begin()->second.get());
#if GRUAGACH_HAS_FLAT_MAP
    chk(h->flat_mp.at(3).get());
#endif
#if GRUAGACH_HAS_FLAT_SET
    chk((*h->flat_st.begin()).get());
#endif
    chk(h->stk.top().get());
    chk(h->q.front().get());
    chk(h->pq.top().get());
    chk(h->pr.second.get());
    chk(std::get<1>(h->tup).get());
    chk(std::get<2>(h->tup)[0].get());
    chk(std::get<GC_PTR(Node)>(h->var1).get());
    chk(std::get<std::map<int, GC_PTR(Node)>>(h->var2).at(9).get());

    chk(h->raw_map.at(1));
    chk(h->raw_umap.at(2));
    chk(h->raw_list.front());
    chk(h->raw_deque.front());
    chk(h->raw_stack.top());
    chk(h->raw_pair.first);
    chk(h->raw_pair.second);
    chk(std::get<1>(h->raw_tuple));
    chk(std::get<Node*>(h->raw_variant));
}

[[gnu::noinline]] void make_stl_cycle() {
    auto* a = GC_NEW(StlCycleNode, 1);
    auto* b = GC_NEW(StlCycleNode, 2);
    auto* c = GC_NEW(StlCycleNode, 3);
    auto* d = GC_NEW(StlCycleNode, 4);
    a->umap.emplace(1, GC_PTR(StlCycleNode)(b));
    b->lst.push_back(GC_PTR(StlCycleNode)(c));
    c->var = GC_PTR(StlCycleNode)(d);
    d->deq.push_back(GC_PTR(StlCycleNode)(a));
}

[[gnu::noinline]] void make_ordered_map_dep() {
    auto* owner = GC_NEW(OrderedContainerOwner, 1);
    auto* child = GC_NEW(Node, 2, true);
    owner->map.emplace(10, GC_PTR(Node)(child));
}

void test_all_stl_containers_major_minor_and_cycles(gruagach::Collector& gc, bool drain_only) {
    gc.drain_all();
    g_destroyed.store(0);
    g_dtor_order.clear();

    // Promote holder to Old BEFORE inserting Young targets (tests Minor GC unbarriered scan!).
    gruagach::GcRoot<AllManagedStl> holder(GC_NEW(AllManagedStl));
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }

    std::vector<int> expected_ids;
    populate_all_stl(holder.get(), expected_ids);

    // Allocate Young garbage so Minor GC genuinely collects.
    for (int i = 0; i < 64; ++i) {
        volatile auto* trash = GC_NEW(Node, 5000 + i);
        (void)trash;
    }

    if (!drain_only) {
        scrub_stack();
        const auto mst = gc.collect_minor();
        CHECK(mst.is_minor_gc);
        CHECK(mst.collected_objects > 0);
        verify_all_stl_live(holder.get());

        scrub_stack();
        (void)gc.collect();
        verify_all_stl_live(holder.get());
    } else {
        verify_all_stl_live(holder.get());
    }

    holder = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);

    // Cross-container cycle reclamation.
    g_destroyed.store(0);
    make_stl_cycle();
    if (!drain_only) {
        scrub_stack();
        const auto st = gc.collect();
        CHECK(st.collected_objects == 4);
    } else {
        gc.drain_all();
    }
    CHECK(g_destroyed.load() == 4);
    CHECK(gc.live_object_count() == 0);

    // Topological destruction: container owner destroyed before dependee inside unordered_map.
    g_dtor_order.clear();
    make_ordered_map_dep();
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    } else {
        gc.drain_all();
    }
    CHECK(g_dtor_order.size() == 2);
    CHECK(g_dtor_order[0] == 1 && g_dtor_order[1] == 2);

    std::printf("[PASS] test_all_stl_containers_major_minor_and_cycles (targets=%zu)\n",
                expected_ids.size());
}

// ---------------------------------------------------------------------------
// Test 3: Managed Object Owning Regular-Heap unique_ptr / shared_ptr
// ---------------------------------------------------------------------------
[[gnu::noinline]] void populate_bridges(SmartPtrOwner* owner) {
    owner->ubridge = std::make_unique<UnmanagedBridge>();
    owner->ubridge->direct = GC_NEW(Node, 701);
    owner->ubridge->map_edges.emplace(1, GC_PTR(Node)(GC_NEW(Node, 702)));

    owner->sbridge = std::make_shared<UnmanagedBridge>();
    owner->sbridge->direct = GC_NEW(Node, 703);
    owner->sbridge->map_edges.emplace(2, GC_PTR(Node)(GC_NEW(Node, 704)));
}

void test_managed_owning_regular_heap_smart_ptrs(gruagach::Collector& gc, bool drain_only) {
    gc.drain_all();
    gruagach::GcRoot<SmartPtrOwner> owner(GC_NEW(SmartPtrOwner));
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }
    populate_bridges(owner.get());
    for (int i = 0; i < 32; ++i) {
        volatile auto* trash = GC_NEW(Node, 6000 + i);
        (void)trash;
    }

    if (!drain_only) {
        scrub_stack();
        const auto mst = gc.collect_minor();
        CHECK(mst.is_minor_gc);
        CHECK(owner->ubridge->direct->canary == kLiveCanary && owner->ubridge->direct->id == 701);
        CHECK(owner->ubridge->map_edges.at(1)->canary == kLiveCanary &&
              owner->ubridge->map_edges.at(1)->id == 702);
        CHECK(owner->sbridge->direct->canary == kLiveCanary && owner->sbridge->direct->id == 703);
        CHECK(owner->sbridge->map_edges.at(2)->canary == kLiveCanary &&
              owner->sbridge->map_edges.at(2)->id == 704);

        scrub_stack();
        (void)gc.collect();
        CHECK(owner->ubridge->direct->id == 701);
        CHECK(owner->sbridge->map_edges.at(2)->id == 704);

        // Release unique_ptr bridge; its GC targets must be collected.
        g_destroyed.store(0);
        owner->ubridge.reset();
        scrub_stack();
        const auto st2 = gc.collect();
        CHECK(st2.collected_objects >= 2);
        CHECK(owner->sbridge->direct->canary == kLiveCanary);
    }

    owner = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_managed_owning_regular_heap_smart_ptrs\n");
}

// ---------------------------------------------------------------------------
// Test 4: Regular-Heap Objects Holding Managed Objects via GcRoot (4,096+ Moveable)
// ---------------------------------------------------------------------------
[[gnu::noinline]] RegularHeapRawHolder* make_unrooted_raw_holder() {
    return new RegularHeapRawHolder(GC_NEW(Node, 9999));
}

void test_regular_heap_holding_managed_via_gc_root_and_moves(gruagach::Collector& gc,
                                                             bool drain_only) {
    gc.drain_all();
    constexpr std::size_t kCount = 4096;  // 4x the old 1,024 explicit root cap!

    // 1. Vector of GcRoot<Node> (forces reallocations + noexcept moves in place!).
    std::vector<gruagach::GcRoot<Node>> vec_roots;
    for (std::size_t i = 0; i < kCount / 2; ++i) {
        vec_roots.emplace_back(GC_NEW(Node, static_cast<int>(i)));
    }

    // 2. Regular-heap domain objects (unique_ptr, shared_ptr, unordered_map<int, GcRoot>).
    std::vector<std::unique_ptr<RegularHeapHolder>> u_holders;
    std::unordered_map<int, std::shared_ptr<RegularHeapHolder>> s_holders;
    for (std::size_t i = 0; i < kCount / 4; ++i) {
        u_holders.push_back(std::make_unique<RegularHeapHolder>(GC_NEW(Node, 10000 + static_cast<int>(i))));
        s_holders.emplace(static_cast<int>(i),
                          std::make_shared<RegularHeapHolder>(GC_NEW(Node, 20000 + static_cast<int>(i))));
    }

    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
        scrub_stack();
        (void)gc.collect_minor();
    }

    for (std::size_t i = 0; i < vec_roots.size(); ++i) {
        CHECK(vec_roots[i]->canary == kLiveCanary && vec_roots[i]->id == static_cast<int>(i));
    }
    for (std::size_t i = 0; i < u_holders.size(); ++i) {
        CHECK(u_holders[i]->root->canary == kLiveCanary &&
              u_holders[i]->root->id == 10000 + static_cast<int>(i));
        CHECK(s_holders.at(static_cast<int>(i))->root->canary == kLiveCanary &&
              s_holders.at(static_cast<int>(i))->root->id == 20000 + static_cast<int>(i));
    }

    // Move-assign a GcRoot over another and verify zero leaks / live retention.
    gruagach::GcRoot<Node> moved_dst(GC_NEW(Node, 55555));
    gruagach::GcRoot<Node> moved_src(GC_NEW(Node, 66666));
    moved_dst = std::move(moved_src);
    CHECK(!moved_src);
    CHECK(moved_dst->id == 66666);

    // Release half the regular-heap holders and verify collection (allow tiny conservative
    // -O0 stack slack for the last loop iteration's temporary pointer).
    u_holders.clear();
    s_holders.clear();
    if (!drain_only) {
        scrub_stack();
        const auto st = gc.collect();
        CHECK(st.collected_objects >= kCount / 2 - 8);
        CHECK(moved_dst->canary == kLiveCanary && moved_dst->id == 66666);
    }

    vec_roots.clear();
    moved_dst = nullptr;

    // Contract check: unmanaged regular-heap object holding a RAW Node* is NOT rooted!
    if (!drain_only) {
        g_destroyed.store(0);
        RegularHeapRawHolder* raw_h = make_unrooted_raw_holder();
        scrub_stack();
        const auto st = gc.collect();
        CHECK(st.collected_objects >= 1);
        CHECK(g_destroyed.load() >= 1);
        delete raw_h;
    }

    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_regular_heap_holding_managed_via_gc_root_and_moves (count=%zu)\n",
                kCount);
}

// ---------------------------------------------------------------------------
// Test 5: Multithreaded O(1) Growable & Movable GcRoot Churn
// ---------------------------------------------------------------------------
void test_multithreaded_o1_gc_root_churn(gruagach::Collector& gc) {
    gc.drain_all();
    g_corruptions.store(0);

    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([t, &stop]() {
            int round = 0;
            while (!stop.load(std::memory_order_acquire)) {
                std::vector<gruagach::GcRoot<Node>> batch;
                for (int i = 0; i < 16; ++i) {
                    batch.emplace_back(GC_NEW(Node, t * 10000 + ((round + i) & 1023)));
                }
                for (const auto& r : batch) {
                    if (r->canary != kLiveCanary) {
                        g_corruptions.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                batch.clear();
                ++round;
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        });
    }

    for (int c = 0; c < 12; ++c) {
        const bool ok = (c & 1) ? gc.collect_minor_async() : gc.collect_async();
        if (ok) {
            gc.wait_for_collection();
            gc.process_deletes();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    stop.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }

    CHECK(g_corruptions.load() == 0);
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_multithreaded_o1_gc_root_churn\n");
}

}  // namespace

int main(int argc, char** argv) {
    bool drain_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--drain-only") == 0) {
            drain_only = true;
        }
    }

    auto& gc = gruagach::Collector::instance();
    test_stl_compile_time_reflection_and_leaf_pruning();
    test_all_stl_containers_major_minor_and_cycles(gc, drain_only);
    test_managed_owning_regular_heap_smart_ptrs(gc, drain_only);
    test_regular_heap_holding_managed_via_gc_root_and_moves(gc, drain_only);
    if (!drain_only) {
        test_multithreaded_o1_gc_root_churn(gc);
    }

    std::printf("test_gc_stl_and_heap_roots%s: ALL PASSED\n",
                drain_only ? " (--drain-only)" : "");
    return 0;
}
