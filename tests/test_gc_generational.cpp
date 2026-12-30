#include "gruagach/gruagach.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

constexpr std::uint64_t kLiveCanary = 0xC0FFEE123456789BULL;
constexpr std::uint64_t kDeadCanary = 0xDEADDEADDEADDEADULL;

std::atomic<std::size_t> g_destroyed{0};
std::atomic<std::size_t> g_corruptions{0};

struct GenNode {
    std::uint64_t canary = kLiveCanary;
    int id = 0;
    GC_PTR(GenNode) child = nullptr;

    explicit GenNode(int i = 0) : id(i) {}
    ~GenNode() {
        canary = kDeadCanary;
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct RawHolder {
    std::uint64_t canary = kLiveCanary;
    GC_MANAGED GenNode* raw_ptr = nullptr;
    ~RawHolder() { canary = kDeadCanary; }
};

struct VecHolder {
    std::uint64_t canary = kLiveCanary;
    GC_MANAGED std::vector<GenNode*> items;
    ~VecHolder() { canary = kDeadCanary; }
};

struct LargeGenNode {
    std::uint64_t canary = kLiveCanary;
    std::byte pad[32 * 1024]{};
    GC_PTR(GenNode) child = nullptr;
    ~LargeGenNode() { canary = kDeadCanary; }
};

struct LeafA {
    std::uint64_t val = 0;
};

struct Leaf8192 {
    std::byte data[8192]{};
};

struct BaseLeft {
    std::uint64_t left_tag = 0x1111;
    GC_PTR(GenNode) left_child = nullptr;
};

struct BaseRight {
    std::uint64_t right_tag = 0x2222;
    GC_PTR(GenNode) right_child = nullptr;
};

struct MultiInhNode : BaseLeft, BaseRight {
    std::uint64_t mid = 0x3333;
};

struct LargeMultiInh {
    std::byte pad[4096]{};
};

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
        : : : "x1","x2","x3","x4","x5","x6","x7","x8","x9",
              "x10","x11","x12","x13","x14","x15","x16","x17","memory");
#endif
}

template <std::size_t N>
struct SizedLeaf {
    std::byte bytes[N]{};
    explicit SizedLeaf(std::byte b = std::byte{7}) { bytes[0] = b; }
};

void test_reflection_flags() {
    const auto& leaf_d = gruagach::descriptor_of<LeafA>();
    CHECK(leaf_d.is_leaf);
    CHECK(!leaf_d.has_unbarriered_ptrs);

    const auto& node_d = gruagach::descriptor_of<GenNode>();
    CHECK(!node_d.is_leaf);
    CHECK(!node_d.has_unbarriered_ptrs);

    const auto& raw_d = gruagach::descriptor_of<RawHolder>();
    CHECK(!raw_d.is_leaf);
    CHECK(raw_d.has_unbarriered_ptrs);

    const auto& vec_d = gruagach::descriptor_of<VecHolder>();
    CHECK(!vec_d.is_leaf);
    CHECK(vec_d.dyn_field_count == 1);

    const auto& untyped_d = gruagach::untyped_descriptor();
    CHECK(!untyped_d.is_leaf);
    CHECK(untyped_d.has_unbarriered_ptrs);
    CHECK(untyped_d.conservative_scan);

    std::printf("[PASS] test_reflection_flags\n");
}

void test_bibop_all_classes_and_interior(gruagach::Collector& gc) {
    gc.drain_all();
    static_assert(sizeof(gruagach::AllocHeader) == 96);

    gruagach::GcRoot<SizedLeaf<16>> l0(GC_NEW(SizedLeaf<16>));
    gruagach::GcRoot<SizedLeaf<128>> l1(GC_NEW(SizedLeaf<128>));
    gruagach::GcRoot<SizedLeaf<300>> l2(GC_NEW(SizedLeaf<300>));
    gruagach::GcRoot<SizedLeaf<700>> l3(GC_NEW(SizedLeaf<700>));
    gruagach::GcRoot<SizedLeaf<1500>> l4(GC_NEW(SizedLeaf<1500>));
    gruagach::GcRoot<SizedLeaf<3000>> l5(GC_NEW(SizedLeaf<3000>));
    gruagach::GcRoot<SizedLeaf<6000>> l6(GC_NEW(SizedLeaf<6000>));
    gruagach::GcRoot<SizedLeaf<12000>> l7(GC_NEW(SizedLeaf<12000>));
    gruagach::GcRoot<SizedLeaf<40000>> lbig(GC_NEW(SizedLeaf<40000>));

    gruagach::GcRoot<GenNode> n0(GC_NEW(GenNode, 1));
    gruagach::GcRoot<GenNode> n1(GC_NEW(GenNode, 2));
    gruagach::GcRoot<MultiInhNode> mi(GC_NEW(MultiInhNode));
    mi->left_child = n0.get();
    mi->right_child = n1.get();

    // Hold only an interior BaseRight* pointer via an explicit GcRoot.
    BaseRight* interior_ptr = static_cast<BaseRight*>(mi.get());
    gruagach::GcRoot<BaseRight> interior_root(interior_ptr);
    mi = nullptr;

    scrub_stack();
    (void)gc.collect();
    scrub_stack();
    (void)gc.collect_minor();

    CHECK(interior_root->right_tag == 0x2222);
    CHECK(interior_root->right_child->canary == kLiveCanary);
    CHECK(l0->bytes[0] == std::byte{7});
    CHECK(l7->bytes[0] == std::byte{7});
    CHECK(lbig->bytes[0] == std::byte{7});

    interior_root = nullptr;
    l0 = nullptr; l1 = nullptr; l2 = nullptr; l3 = nullptr;
    l4 = nullptr; l5 = nullptr; l6 = nullptr; l7 = nullptr; lbig = nullptr;
    n0 = nullptr; n1 = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_bibop_all_classes_and_interior\n");
}

[[gnu::noinline]] void create_old_young_scenario(gruagach::GcRoot<GenNode>& old_root,
                                                 gruagach::Collector& gc,
                                                 bool use_async_minor) {
    old_root = GC_NEW(GenNode, 100);
    // Unreachable Old garbage created before first Major GC.
    GenNode* old_garbage = GC_NEW(GenNode, 999);
    (void)old_garbage;

    // First Major GC promotes old_root into Old gen.
    scrub_stack();
    (void)gc.collect();

    // Allocate a Young survivor linked from Old, plus Young garbage.
    GenNode* young_live = GC_NEW(GenNode, 200);
    old_root->child = young_live;
    young_live = nullptr;

    for (int i = 0; i < 64; ++i) {
        volatile auto* trash = GC_NEW(GenNode, 1000 + i);
        (void)trash;
    }

    // Create unreachable Old object (keep it alive via temp root during promotion).
    gruagach::GcRoot<GenNode> temp_old(GC_NEW(GenNode, 777));
    scrub_stack();
    const auto promote_st = gc.collect();
    CHECK(!promote_st.is_minor_gc);
    // Now drop temp_old so it is an unreachable Old object!
    temp_old = nullptr;

    // Re-attach a BRAND NEW Young object to old_root (Old->Young barrier!).
    GenNode* young_after = GC_NEW(GenNode, 300);
    old_root->child = young_after;
    young_after = nullptr;

    for (int i = 0; i < 64; ++i) {
        volatile auto* trash = GC_NEW(GenNode, 2000 + i);
        (void)trash;
    }

    // Run Minor GC: must collect Young garbage, preserve old_root->child (id==300),
    // and NOT collect unreachable Old object (id==777) until next Major GC.
    const std::size_t live_before_minor = gc.live_object_count();
    scrub_stack();
    gruagach::CollectionStats mst{};
    if (use_async_minor) {
        CHECK(gc.collect_minor_async());
        gc.wait_for_collection();
        mst = gc.last_stats();
        gc.process_deletes();
    } else {
        mst = gc.collect_minor();
    }
    CHECK(mst.is_minor_gc);
    CHECK(mst.collected_objects > 0);
    CHECK(gc.live_object_count() < live_before_minor);
    CHECK(old_root->child != nullptr);
    CHECK(old_root->child->canary == kLiveCanary);
    CHECK(old_root->child->id == 300);
    // At least old_root (1), young_after (1), and unreachable old (777) remain.
    CHECK(gc.live_object_count() >= 3);

    // Major GC must reclaim the unreachable Old object (id==777).
    scrub_stack();
    const auto maj = gc.collect();
    CHECK(!maj.is_minor_gc);
    CHECK(maj.collected_objects >= 1);
    CHECK(old_root->child->canary == kLiveCanary);
    CHECK(old_root->child->id == 300);
}

void test_old_to_young_and_sticky_cards(gruagach::Collector& gc) {
    gc.drain_all();
    gruagach::GcRoot<GenNode> old_root(nullptr);
    create_old_young_scenario(old_root, gc, false);
    CHECK(old_root->child->canary == kLiveCanary);

    // Sticky card test: run 5 consecutive Minor GCs WITHOUT rewriting old_root->child!
    for (int r = 0; r < 5; ++r) {
        for (int i = 0; i < 32; ++i) {
            volatile auto* trash = GC_NEW(GenNode, 3000 + i);
            (void)trash;
        }
        scrub_stack();
        const auto mst = gc.collect_minor();
        CHECK(mst.is_minor_gc);
        CHECK(old_root->child->canary == kLiveCanary);
        CHECK(old_root->child->id == 300);
    }

    old_root = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);

    // Async Minor GC variant.
    gruagach::GcRoot<GenNode> old_root2(nullptr);
    create_old_young_scenario(old_root2, gc, true);
    old_root2 = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_old_to_young_and_sticky_cards\n");
}

[[gnu::noinline]] void test_unbarriered_old_to_young(gruagach::Collector& gc) {
    gc.drain_all();

    gruagach::GcRoot<RawHolder> old_raw(GC_NEW(RawHolder));
    gruagach::GcRoot<VecHolder> old_vec(GC_NEW(VecHolder));
    void* untyped_mem = gruagach::Collector::instance().allocate(
        sizeof(void*) * 4, alignof(void*), &gruagach::untyped_descriptor());
    gruagach::GcRoot<void> old_untyped(untyped_mem);

    // Promote all three holders to Old generation.
    scrub_stack();
    (void)gc.collect();

    // Attach Young objects via unbarriered raw pointer, std::vector, and untyped buffer.
    {
        auto* y_raw = GC_NEW(GenNode, 401);
        auto* y_vec = GC_NEW(GenNode, 402);
        auto* y_unt = GC_NEW(GenNode, 403);
        old_raw->raw_ptr = y_raw;
        old_vec->items.push_back(y_vec);
        std::memcpy(old_untyped.get(), &y_unt, sizeof(y_unt));
    }

    // Allocate Young garbage and clear stack.
    for (int i = 0; i < 64; ++i) {
        volatile auto* trash = GC_NEW(GenNode, 4000 + i);
        (void)trash;
    }

    scrub_stack();
    const auto mst = gc.collect_minor();
    CHECK(mst.is_minor_gc);
    CHECK(old_raw->raw_ptr != nullptr && old_raw->raw_ptr->canary == kLiveCanary &&
          old_raw->raw_ptr->id == 401);
    CHECK(!old_vec->items.empty() && old_vec->items[0]->canary == kLiveCanary &&
          old_vec->items[0]->id == 402);
    GenNode* recovered_unt = nullptr;
    std::memcpy(&recovered_unt, old_untyped.get(), sizeof(recovered_unt));
    CHECK(recovered_unt != nullptr && recovered_unt->canary == kLiveCanary &&
          recovered_unt->id == 403);

    old_raw = nullptr;
    old_vec = nullptr;
    old_untyped = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_unbarriered_old_to_young\n");
}

void test_large_old_to_young(gruagach::Collector& gc) {
    gc.drain_all();
    gruagach::GcRoot<LargeGenNode> old_big(GC_NEW(LargeGenNode));
    scrub_stack();
    (void)gc.collect();

    {
        auto* y = GC_NEW(GenNode, 505);
        old_big->child = y;
    }
    for (int i = 0; i < 64; ++i) {
        volatile auto* trash = GC_NEW(GenNode, 5000 + i);
        (void)trash;
    }

    scrub_stack();
    const auto mst = gc.collect_minor();
    CHECK(mst.is_minor_gc);
    CHECK(old_big->canary == kLiveCanary);
    CHECK(old_big->child != nullptr && old_big->child->canary == kLiveCanary &&
          old_big->child->id == 505);

    old_big = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_large_old_to_young\n");
}

void test_concurrent_minor_and_major_stress(gruagach::Collector& gc) {
    gc.drain_all();
    gruagach::GcRoot<GenNode> old_a(GC_NEW(GenNode, 1));
    gruagach::GcRoot<GenNode> old_b(GC_NEW(GenNode, 2));
    gruagach::GcRoot<VecHolder> old_vec(GC_NEW(VecHolder));
    old_vec->items.push_back(nullptr);
    scrub_stack();
    (void)gc.collect();

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> iters{0};
    std::thread worker([&]() {
        GenNode* live_y = GC_NEW(GenNode, 600);
        old_a->child = live_y;
        while (!stop.load(std::memory_order_acquire)) {
            const auto i = iters.fetch_add(1, std::memory_order_relaxed);
            if ((i % 3) == 0) {
                old_b->child = live_y;
                old_a->child = nullptr;
                old_vec->items[0] = nullptr;
            } else if ((i % 3) == 1) {
                old_vec->items[0] = live_y;
                old_a->child = nullptr;
                old_b->child = nullptr;
            } else {
                old_a->child = live_y;
                old_b->child = nullptr;
                old_vec->items[0] = nullptr;
                auto* trash = GC_NEW(GenNode, 6000 + static_cast<int>(i & 255));
                if (trash->canary != kLiveCanary) {
                    g_corruptions.fetch_add(1, std::memory_order_relaxed);
                }
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
            if (live_y->canary != kLiveCanary || live_y->id != 600) {
                g_corruptions.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    for (int c = 0; c < 20; ++c) {
        const bool ok = (c % 4 == 3) ? gc.collect_async() : gc.collect_minor_async();
        if (ok) {
            std::this_thread::sleep_for(std::chrono::microseconds(250));
            gc.wait_for_collection();
            gc.process_deletes();
        }
    }

    stop.store(true, std::memory_order_release);
    worker.join();

    CHECK(g_corruptions.load() == 0);
    old_a = nullptr;
    old_b = nullptr;
    old_vec = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_concurrent_minor_and_major_stress (iters=%llu)\n",
                static_cast<unsigned long long>(iters.load()));
}

void test_auto_generational_scheduling(gruagach::Collector& gc) {
    gc.drain_all();
    gruagach::CollectorConfig orig = gc.config();

    gruagach::CollectorConfig cfg{};
    cfg.drain_on_exit = true;
    cfg.ordered_destruction = true;
    cfg.auto_mode = gruagach::AutoCollectMode::Sync;
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::OnTrigger;
    cfg.min_heap_bytes = 256 * 1024;
    cfg.heap_growth_percent = 50;
    cfg.min_gc_interval_ms = 0;
    cfg.enable_generational_minor_gc = true;
    cfg.minor_cycles_per_major = 3;
    gc.configure(cfg);

    // First Major GC seeds Old generation so auto Minor GCs engage.
    gruagach::GcRoot<GenNode> anchor(GC_NEW(GenNode, 42));
    scrub_stack();
    (void)gc.collect();

    std::size_t saw_minor = 0;
    for (int i = 0; i < 6000; ++i) {
        volatile auto* p = GC_NEW(SizedLeaf<1024>);
        (void)p;
        if (gc.last_stats().is_minor_gc) {
            ++saw_minor;
        }
    }
    CHECK(saw_minor > 0);
    CHECK(anchor->canary == kLiveCanary && anchor->id == 42);

    anchor = nullptr;
    gc.configure(orig);
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_auto_generational_scheduling (minor_observations=%zu)\n", saw_minor);
}

}  // namespace

int main() {
    auto& gc = gruagach::Collector::instance();
    test_reflection_flags();
    test_bibop_all_classes_and_interior(gc);
    test_old_to_young_and_sticky_cards(gc);
    test_unbarriered_old_to_young(gc);
    test_large_old_to_young(gc);
    test_concurrent_minor_and_major_stress(gc);
    test_auto_generational_scheduling(gc);
    std::printf("test_gc_generational: ALL PASSED\n");
    return 0;
}
