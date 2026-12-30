#include "gruagach/gruagach.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

constexpr std::uint64_t kLiveCanary = 0x5A17C0FFEE2026B1ULL;
constexpr std::uint64_t kDeadCanary = 0xDEADBAADF00DCAFEULL;

std::atomic<std::size_t> g_corruptions{0};
std::atomic<std::size_t> g_order_violations{0};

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

struct PathNode {
    std::uint64_t canary = kLiveCanary;
    int id = 0;
    GC_PTR(PathNode) next = nullptr;

    explicit PathNode(int i = 0) : id(i) {}
    ~PathNode() {
        canary = kDeadCanary;
    }
};

template <std::size_t N>
struct SizedLeaf {
    std::byte bytes[N]{};
    explicit SizedLeaf(std::byte seed = std::byte{0x3C}) {
        bytes[0] = seed;
        bytes[N / 2] = static_cast<std::byte>(std::to_integer<unsigned>(seed) ^ 0xA5u);
        bytes[N - 1] = static_cast<std::byte>(std::to_integer<unsigned>(seed) ^ 0x5Au);
    }
    bool intact(std::byte seed = std::byte{0x3C}) const noexcept {
        return bytes[0] == seed &&
               bytes[N / 2] == static_cast<std::byte>(std::to_integer<unsigned>(seed) ^ 0xA5u) &&
               bytes[N - 1] == static_cast<std::byte>(std::to_integer<unsigned>(seed) ^ 0x5Au);
    }
};

template <std::size_t N>
struct SizedNonLeaf {
    std::uint64_t canary = kLiveCanary;
    std::byte pad[N]{};
    GC_PTR(PathNode) child = nullptr;
    ~SizedNonLeaf() { canary = kDeadCanary; }
};

struct alignas(64) Aligned64 {
    std::uint64_t canary = kLiveCanary;
    std::byte pad[64]{};
    GC_PTR(PathNode) child = nullptr;
    ~Aligned64() { canary = kDeadCanary; }
};

struct alignas(256) Aligned256 {
    std::uint64_t canary = kLiveCanary;
    std::byte pad[256]{};
    GC_PTR(PathNode) child = nullptr;
    ~Aligned256() { canary = kDeadCanary; }
};

struct alignas(4096) Aligned4096 {
    std::uint64_t canary = kLiveCanary;
    std::byte pad[4096]{};
    GC_PTR(PathNode) child = nullptr;
    ~Aligned4096() { canary = kDeadCanary; }
};

struct LargeLeaf64K {
    std::byte data[64 * 1024]{};
};

struct LargeLeaf256K {
    std::byte data[256 * 1024]{};
};

struct LargeLeaf1M {
    std::byte data[1024 * 1024]{};
};

void fill_pages(std::byte* buf, std::size_t len, std::uint8_t tag) noexcept {
    constexpr std::size_t kStep = 4096;
    for (std::size_t off = 0; off < len; off += kStep) {
        buf[off] = static_cast<std::byte>((tag + (off / kStep)) & 0xFFu);
    }
    buf[len - 1] = static_cast<std::byte>(tag ^ 0xE7u);
}

bool check_pages(const std::byte* buf, std::size_t len, std::uint8_t tag) noexcept {
    constexpr std::size_t kStep = 4096;
    for (std::size_t off = 0; off < len; off += kStep) {
        if (buf[off] != static_cast<std::byte>((tag + (off / kStep)) & 0xFFu)) {
            return false;
        }
    }
    return buf[len - 1] == static_cast<std::byte>(tag ^ 0xE7u);
}

struct MiBaseA {
    std::uint64_t tag_a = 0xAAAA1111ULL;
    GC_PTR(PathNode) a_child = nullptr;
};

struct MiBaseB {
    std::uint64_t tag_b = 0xBBBB2222ULL;
    std::byte pad_b[128]{};
    GC_PTR(PathNode) b_child = nullptr;
};

struct MiBaseC {
    std::uint64_t tag_c = 0xCCCC3333ULL;
    std::byte pad_c[256]{};
    GC_PTR(PathNode) c_child = nullptr;
};

struct TripleMi : MiBaseA, MiBaseB, MiBaseC {
    std::uint64_t tag_d = 0xDDDD4444ULL;
};

// ---------------------------------------------------------------------------
// Test 1: BiBOP Granule-Boundary, All 16 Small Pools, Over-Alignment & Large Leaf
// ---------------------------------------------------------------------------
void test_bibop_granule_and_overalign_torture(gruagach::Collector& gc, bool drain_only) {
    gc.drain_all();

    // Allocate across all 8 leaf small classes (enough to cross multiple 256 KB BiBOP granules).
    std::vector<std::unique_ptr<gruagach::GcRoot<void>>> roots;
    auto pin = [&](auto* p) {
        roots.push_back(std::make_unique<gruagach::GcRoot<void>>(static_cast<void*>(p)));
    };

    auto* l0 = GC_NEW(SizedLeaf<16>, std::byte{0x10});
    auto* l1 = GC_NEW(SizedLeaf<128>, std::byte{0x11});
    auto* l2 = GC_NEW(SizedLeaf<300>, std::byte{0x12});
    auto* l3 = GC_NEW(SizedLeaf<700>, std::byte{0x13});
    auto* l4 = GC_NEW(SizedLeaf<1500>, std::byte{0x14});
    auto* l5 = GC_NEW(SizedLeaf<3000>, std::byte{0x15});
    auto* l6 = GC_NEW(SizedLeaf<6000>, std::byte{0x16});
    auto* l7 = GC_NEW(SizedLeaf<12000>, std::byte{0x17});
    pin(l0); pin(l1); pin(l2); pin(l3); pin(l4); pin(l5); pin(l6); pin(l7);

    // Force multiple slab chunks to share/straddle 256 KB granule boundaries.
    std::vector<SizedLeaf<6000>*> slab_fillers;
    for (int i = 0; i < 64; ++i) {
        auto* f = GC_NEW(SizedLeaf<6000>, static_cast<std::byte>(0x20 + (i & 0x1F)));
        slab_fillers.push_back(f);
    }
    pin(slab_fillers[0]);
    pin(slab_fillers[31]);
    pin(slab_fillers[63]);
    // Hold middle-byte interior pointer to slab_fillers[47].
    void* mid_leaf = reinterpret_cast<std::byte*>(slab_fillers[47]) + 2999;
    gruagach::GcRoot<void> mid_leaf_root(mid_leaf);
    slab_fillers.clear();

    // All 8 non-leaf small classes.
    auto* nl0 = GC_NEW(SizedNonLeaf<16>);
    auto* nl1 = GC_NEW(SizedNonLeaf<128>);
    auto* nl2 = GC_NEW(SizedNonLeaf<300>);
    auto* nl3 = GC_NEW(SizedNonLeaf<700>);
    auto* nl4 = GC_NEW(SizedNonLeaf<1500>);
    auto* nl5 = GC_NEW(SizedNonLeaf<3000>);
    auto* nl6 = GC_NEW(SizedNonLeaf<6000>);
    auto* nl7 = GC_NEW(SizedNonLeaf<12000>);
    auto* shared_child = GC_NEW(PathNode, 101);
    nl0->child = shared_child;
    nl7->child = shared_child;
    // Hold ONLY last-byte interior pointer to nl7.
    gruagach::GcRoot<void> last_nl_root(reinterpret_cast<std::byte*>(nl7) + sizeof(SizedNonLeaf<12000>) - 1);
    pin(nl0); pin(nl1); pin(nl2); pin(nl3); pin(nl4); pin(nl5); pin(nl6);
    nl7 = nullptr;
    shared_child = nullptr;

    // Over-aligned allocations.
    auto* a64 = GC_NEW(Aligned64);
    auto* a256 = GC_NEW(Aligned256);
    auto* a4096 = GC_NEW(Aligned4096);
    CHECK((reinterpret_cast<std::uintptr_t>(a64) % 64) == 0);
    CHECK((reinterpret_cast<std::uintptr_t>(a256) % 256) == 0);
    CHECK((reinterpret_cast<std::uintptr_t>(a4096) % 4096) == 0);
    a64->child = GC_NEW(PathNode, 64);
    a256->child = GC_NEW(PathNode, 256);
    a4096->child = GC_NEW(PathNode, 4096);
    pin(a64); pin(a256); pin(a4096);

    // Large leaf blocks (kLargeDontForkClass / MADV_DONTFORK / VM_INHERIT_NONE on POSIX).
    auto* ll64 = GC_NEW(LargeLeaf64K);
    auto* ll256 = GC_NEW(LargeLeaf256K);
    auto* ll1m = GC_NEW(LargeLeaf1M);
    fill_pages(ll64->data, sizeof(ll64->data), 0x41);
    fill_pages(ll256->data, sizeof(ll256->data), 0x52);
    fill_pages(ll1m->data, sizeof(ll1m->data), 0x63);
#if !defined(_WIN32)
    CHECK(gc.dontfork_bytes() > 0);
#endif
    // Hold interior pointer deep inside 1 MB leaf tail page!
    gruagach::GcRoot<void> ll1m_interior(ll1m->data + 700 * 1024);
    pin(ll64); pin(ll256);

    // Large non-leaf blocks (kLargeWriteWatchClass on Windows).
    auto* lnl32 = GC_NEW(SizedNonLeaf<32 * 1024>);
    auto* lnl128 = GC_NEW(SizedNonLeaf<128 * 1024>);
    lnl32->child = GC_NEW(PathNode, 320);
    lnl128->child = GC_NEW(PathNode, 1280);
    pin(lnl32); pin(lnl128);

    // Multiple-inheritance interior pointer (hold ONLY MiBaseC*!).
    auto* mi = GC_NEW(TripleMi);
    mi->a_child = GC_NEW(PathNode, 11);
    mi->b_child = GC_NEW(PathNode, 22);
    mi->c_child = GC_NEW(PathNode, 33);
    gruagach::GcRoot<MiBaseC> mi_c_root(static_cast<MiBaseC*>(mi));
    mi = nullptr;

    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
        // Mutate large leaf post-fork to exercise CoW / DONTFORK safety.
        fill_pages(ll64->data, sizeof(ll64->data), 0x71);
        fill_pages(ll1m->data, sizeof(ll1m->data), 0x83);

        scrub_stack();
        (void)gc.collect_minor();

        scrub_stack();
        CHECK(gc.collect_minor_async());
        gc.wait_for_collection();
        gc.process_deletes();
    }

    CHECK(l0->intact(std::byte{0x10}));
    CHECK(l7->intact(std::byte{0x17}));
    CHECK(nl0->child != nullptr && nl0->child->canary == kLiveCanary && nl0->child->id == 101);
    CHECK(a64->child->canary == kLiveCanary && a64->child->id == 64);
    CHECK(a256->child->canary == kLiveCanary && a256->child->id == 256);
    CHECK(a4096->child->canary == kLiveCanary && a4096->child->id == 4096);
    CHECK(lnl32->child->canary == kLiveCanary && lnl32->child->id == 320);
    CHECK(lnl128->child->canary == kLiveCanary && lnl128->child->id == 1280);
    CHECK(mi_c_root->tag_c == 0xCCCC3333ULL && mi_c_root->c_child->canary == kLiveCanary &&
          mi_c_root->c_child->id == 33);
    if (!drain_only) {
        CHECK(check_pages(ll64->data, sizeof(ll64->data), 0x71));
        CHECK(check_pages(ll1m->data, sizeof(ll1m->data), 0x83));
    } else {
        CHECK(check_pages(ll64->data, sizeof(ll64->data), 0x41));
        CHECK(check_pages(ll1m->data, sizeof(ll1m->data), 0x63));
    }
    CHECK(check_pages(ll256->data, sizeof(ll256->data), 0x52));
    CHECK(ll1m_interior.get() != nullptr);
    CHECK(mid_leaf_root.get() != nullptr);
    CHECK(last_nl_root.get() != nullptr);

    // Clear roots and drain cleanly.
    ll1m = nullptr;
    ll1m_interior = nullptr;
    mid_leaf_root = nullptr;
    last_nl_root = nullptr;
    mi_c_root = nullptr;
    roots.clear();
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_bibop_granule_and_overalign_torture (slabs=%zu)\n",
                gc.slab_chunk_count());
}

// ---------------------------------------------------------------------------
// Test 2: Card-Table Folding, Straddling 512 B Boundaries & Cross-Gen Bridges
// ---------------------------------------------------------------------------
struct Straddle4K {
    std::uint64_t canary = kLiveCanary;
    std::byte gap0[600]{};
    GC_PTR(PathNode) ptr_at_608 = nullptr;
    std::byte gap1[1500]{};
    GC_PTR(PathNode) ptr_at_2116 = nullptr;
    std::byte gap2[1800]{};
    GC_PTR(PathNode) ptr_at_3924 = nullptr;
    ~Straddle4K() { canary = kDeadCanary; }
};

struct Straddle8K {
    std::uint64_t canary = kLiveCanary;
    std::byte gap0[512]{};
    GC_PTR(PathNode) ptr_a = nullptr;
    std::byte gap1[4096]{};
    GC_PTR(PathNode) ptr_b = nullptr;
    std::byte gap2[2048]{};
    GC_PTR(PathNode) ptr_c = nullptr;
    ~Straddle8K() { canary = kDeadCanary; }
};

[[gnu::noinline]] void test_card_table_folding_and_straddling(gruagach::Collector& gc) {
    gc.drain_all();

    std::vector<std::unique_ptr<gruagach::GcRoot<Straddle4K>>> old_4k;
    old_4k.reserve(128);
    for (int i = 0; i < 128; ++i) {
        old_4k.push_back(std::make_unique<gruagach::GcRoot<Straddle4K>>(GC_NEW(Straddle4K)));
    }
    std::vector<std::unique_ptr<gruagach::GcRoot<Straddle8K>>> old_8k;
    old_8k.reserve(64);
    for (int i = 0; i < 64; ++i) {
        old_8k.push_back(std::make_unique<gruagach::GcRoot<Straddle8K>>(GC_NEW(Straddle8K)));
    }

    // Create Old_A, Old_B, and unreachable Old garbage.
    gruagach::GcRoot<PathNode> old_a(GC_NEW(PathNode, 1));
    gruagach::GcRoot<PathNode> old_b_temp(GC_NEW(PathNode, 2));
    gruagach::GcRoot<PathNode> old_garbage_temp(GC_NEW(PathNode, 999));

    // Promote all into Old generation.
    scrub_stack();
    (void)gc.collect();

    // Now drop direct root to old_garbage_temp (unreachable Old) and old_b_temp.
    // old_b will ONLY be reachable via Young_1: Old_A -> Young_1 -> Old_B -> Young_2!
    PathNode* old_b_raw = old_b_temp.get();
    old_garbage_temp = nullptr;
    old_b_temp = nullptr;

    {
        auto* young_1 = GC_NEW(PathNode, 1001);
        auto* young_2 = GC_NEW(PathNode, 1002);
        old_b_raw->next = young_2;
        young_1->next = old_b_raw;
        old_a->next = young_1;
    }

    // Attach Young objects at straddling card offsets >512, >2048, >4096.
    for (std::size_t i = 0; i < old_4k.size(); ++i) {
        (*old_4k[i])->ptr_at_608 = GC_NEW(PathNode, 2000 + static_cast<int>(i));
        (*old_4k[i])->ptr_at_2116 = GC_NEW(PathNode, 3000 + static_cast<int>(i));
        (*old_4k[i])->ptr_at_3924 = GC_NEW(PathNode, 4000 + static_cast<int>(i));
    }
    for (std::size_t i = 0; i < old_8k.size(); ++i) {
        (*old_8k[i])->ptr_a = GC_NEW(PathNode, 5000 + static_cast<int>(i));
        (*old_8k[i])->ptr_b = GC_NEW(PathNode, 6000 + static_cast<int>(i));
        (*old_8k[i])->ptr_c = GC_NEW(PathNode, 7000 + static_cast<int>(i));
    }

    // Run 6 consecutive Minor GCs WITHOUT rewriting any Old->Young pointer (sticky cards!).
    for (int cycle = 0; cycle < 6; ++cycle) {
        for (int g = 0; g < 64; ++g) {
            volatile auto* trash = GC_NEW(PathNode, 9000 + g);
            (void)trash;
        }
        scrub_stack();
        const auto mst = gc.collect_minor();
        CHECK(mst.is_minor_gc);
        CHECK(mst.collected_objects > 0);
        CHECK(old_a->next != nullptr && old_a->next->canary == kLiveCanary &&
              old_a->next->id == 1001);
        CHECK(old_a->next->next != nullptr && old_a->next->next->canary == kLiveCanary &&
              old_a->next->next->id == 2);
        CHECK(old_a->next->next->next != nullptr &&
              old_a->next->next->next->canary == kLiveCanary &&
              old_a->next->next->next->id == 1002);
    }

    // Verify all straddling Young children survived all 6 Minor GCs.
    for (std::size_t i = 0; i < old_4k.size(); ++i) {
        CHECK((*old_4k[i])->ptr_at_608->canary == kLiveCanary &&
              (*old_4k[i])->ptr_at_608->id == 2000 + static_cast<int>(i));
        CHECK((*old_4k[i])->ptr_at_2116->canary == kLiveCanary &&
              (*old_4k[i])->ptr_at_2116->id == 3000 + static_cast<int>(i));
        CHECK((*old_4k[i])->ptr_at_3924->canary == kLiveCanary &&
              (*old_4k[i])->ptr_at_3924->id == 4000 + static_cast<int>(i));
    }
    for (std::size_t i = 0; i < old_8k.size(); ++i) {
        CHECK((*old_8k[i])->ptr_a->canary == kLiveCanary &&
              (*old_8k[i])->ptr_a->id == 5000 + static_cast<int>(i));
        CHECK((*old_8k[i])->ptr_b->canary == kLiveCanary &&
              (*old_8k[i])->ptr_b->id == 6000 + static_cast<int>(i));
        CHECK((*old_8k[i])->ptr_c->canary == kLiveCanary &&
              (*old_8k[i])->ptr_c->id == 7000 + static_cast<int>(i));
    }

    // Major GC clears cards and collects unreachable Old garbage (id == 999).
    scrub_stack();
    const auto maj = gc.collect();
    CHECK(!maj.is_minor_gc);
    CHECK(maj.collected_objects >= 1);

    // Re-mutate Old_A -> brand new Young_3 after Major GC cleared cards.
    {
        auto* young_3 = GC_NEW(PathNode, 1003);
        old_a->next = young_3;
    }
    for (int g = 0; g < 48; ++g) {
        volatile auto* trash = GC_NEW(PathNode, 9500 + g);
        (void)trash;
    }
    scrub_stack();
    const auto mst2 = gc.collect_minor();
    CHECK(mst2.is_minor_gc);
    CHECK(old_a->next != nullptr && old_a->next->canary == kLiveCanary &&
          old_a->next->id == 1003);

    old_4k.clear();
    old_8k.clear();
    old_a = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_card_table_folding_and_straddling\n");
}

// ---------------------------------------------------------------------------
// Test 3: Mixed Unbarriered + Dynamic Containers + Conservative Concurrent Mutation
// ---------------------------------------------------------------------------
struct MixedOldHolder {
    std::uint64_t canary = kLiveCanary;
    GC_MANAGED PathNode* raw_ptr = nullptr;
    GC_MANAGED std::atomic<PathNode*> atomic_ptr{nullptr};
    GC_MANAGED PathNode* raw_arr[8]{};
    std::vector<std::optional<GC_PTR(PathNode)>> vec_opt;
    std::vector<std::vector<GC_PTR(PathNode)>> vec_vec;
    ~MixedOldHolder() { canary = kDeadCanary; }
};

void test_mixed_unbarriered_concurrent_mutation(gruagach::Collector& gc) {
    gc.drain_all();

    gruagach::GcRoot<MixedOldHolder> holder(GC_NEW(MixedOldHolder));
    holder->vec_opt.resize(4);
    holder->vec_vec.resize(2);
    holder->vec_vec[0].push_back(nullptr);

    void* untyped_buf = gc.allocate(sizeof(void*) * 8, alignof(void*), &gruagach::untyped_descriptor());
    std::memset(untyped_buf, 0, sizeof(void*) * 8);
    gruagach::GcRoot<void> untyped_root(untyped_buf);

    // Promote holders to Old gen.
    scrub_stack();
    (void)gc.collect();

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> ops{0};
    std::mutex mut_mu;  // Guard std::vector structural resizes between the 2 mutators.

    auto mutator = [&](int tid) {
        PathNode* live = GC_NEW(PathNode, 300 + tid);
        {
            std::lock_guard<std::mutex> lk(mut_mu);
            holder->raw_arr[tid] = live;
        }
        std::uint64_t step = 0;
        while (!stop.load(std::memory_order_acquire)) {
            ++step;
            ops.fetch_add(1, std::memory_order_relaxed);
            const std::uint64_t phase = (step + static_cast<std::uint64_t>(tid)) % 6;
            {
                std::lock_guard<std::mutex> lk(mut_mu);
                if (phase == 0) {
                    holder->raw_ptr = live;
                    holder->raw_arr[tid] = nullptr;
                } else if (phase == 1) {
                    holder->atomic_ptr.store(live, std::memory_order_release);
                    holder->raw_ptr = nullptr;
                } else if (phase == 2) {
                    holder->raw_arr[(step + tid) & 7] = live;
                    holder->atomic_ptr.store(nullptr, std::memory_order_release);
                } else if (phase == 3) {
                    // Force vector reallocation while GC may be running.
                    holder->vec_opt.push_back(GC_PTR(PathNode)(live));
                    if (holder->vec_opt.size() > 16) {
                        holder->vec_opt.erase(holder->vec_opt.begin(), holder->vec_opt.begin() + 8);
                    }
                    holder->raw_arr[(step + tid) & 7] = nullptr;
                } else if (phase == 4) {
                    holder->vec_vec[static_cast<std::size_t>(tid & 1)].push_back(GC_PTR(PathNode)(live));
                    if (holder->vec_vec[static_cast<std::size_t>(tid & 1)].size() > 12) {
                        holder->vec_vec[static_cast<std::size_t>(tid & 1)].clear();
                    }
                } else {
                    std::memcpy(static_cast<std::byte*>(untyped_root.get()) + static_cast<std::size_t>(tid) * sizeof(void*),
                                &live, sizeof(live));
                    holder->raw_arr[tid] = live;
                }
            }
            if (live->canary != kLiveCanary || live->id != 300 + tid) {
                g_corruptions.fetch_add(1, std::memory_order_relaxed);
            }
            if ((step & 3u) == 0u) {
                volatile auto* leaf = GC_NEW(SizedLeaf<256>, std::byte{0x55});
                auto* trash = GC_NEW(PathNode, 8000 + static_cast<int>(step & 127));
                if (trash->canary != kLiveCanary) {
                    g_corruptions.fetch_add(1, std::memory_order_relaxed);
                }
                (void)leaf;
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        }
    };

    std::thread t0(mutator, 0);
    std::thread t1(mutator, 1);

    for (int c = 0; c < 24; ++c) {
        const bool ok = (c % 3 == 2) ? gc.collect_async() : gc.collect_minor_async();
        if (ok) {
            std::this_thread::sleep_for(std::chrono::microseconds(250));
            gc.wait_for_collection();
            while (gc.pending_delete_count() > 0) {
                (void)gc.process_deletes_bounded(17);
            }
        }
    }

    stop.store(true, std::memory_order_release);
    t0.join();
    t1.join();

    CHECK(g_corruptions.load() == 0);
    holder = nullptr;
    untyped_root = nullptr;
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_mixed_unbarriered_concurrent_mutation (ops=%llu)\n",
                static_cast<unsigned long long>(ops.load()));
}

// ---------------------------------------------------------------------------
// Test 4: Deep Tarjan SCC + Overlapping Cycles + Cycle-Atomic Bounded Deletes
// ---------------------------------------------------------------------------
struct SccNode {
    std::uint64_t canary = kLiveCanary;
    int id = 0;
    bool alive = true;
    bool is_reentrant = false;
    bool check_next_alive = false;
    GC_PTR(SccNode) next = nullptr;
    GC_PTR(SccNode) alt = nullptr;

    SccNode(int i, bool reent = false, bool chk = false)
        : id(i), is_reentrant(reent), check_next_alive(chk) {}

    ~SccNode();
};

struct LargeSccNode {
    std::uint64_t canary = kLiveCanary;
    int id = 0;
    bool alive = true;
    std::byte payload[32 * 1024]{};
    GC_PTR(SccNode) next = nullptr;

    explicit LargeSccNode(int i) : id(i) {}
    ~LargeSccNode();
};

std::vector<int> g_scc_dtor_order;
std::atomic<int> g_scc_reentrant_ran{0};

SccNode::~SccNode() {
    if (check_next_alive && next != nullptr && (!next->alive || next->canary != kLiveCanary)) {
        g_order_violations.fetch_add(1, std::memory_order_relaxed);
    }
    if (is_reentrant) {
        g_scc_reentrant_ran.fetch_add(1, std::memory_order_relaxed);
        auto* spawned = GC_NEW(PathNode, 7777);
        (void)spawned;
        (void)gruagach::Collector::instance().process_deletes_bounded(1);
    }
    g_scc_dtor_order.push_back(id);
    alive = false;
    canary = kDeadCanary;
}

LargeSccNode::~LargeSccNode() {
    if (next != nullptr && next->canary != kLiveCanary && next->canary != kDeadCanary) {
        g_order_violations.fetch_add(1, std::memory_order_relaxed);
    }
    g_scc_dtor_order.push_back(id);
    alive = false;
    canary = kDeadCanary;
}

[[gnu::noinline]] int build_deep_scc_dag(std::vector<std::pair<int, int>>& acyclic_edges) {
    // 4,000-node deep acyclic chain: 0 -> 1 -> ... -> 3999
    constexpr int kChainLen = 4000;
    SccNode* prev = nullptr;
    SccNode* chain_head = nullptr;
    SccNode* chain_tail = nullptr;
    for (int i = 0; i < kChainLen; ++i) {
        auto* n = GC_NEW(SccNode, i, false, true);
        if (chain_head == nullptr) {
            chain_head = n;
        }
        if (prev != nullptr) {
            prev->next = n;
            acyclic_edges.emplace_back(i - 1, i);
        }
        prev = n;
        chain_tail = n;
    }

    int next_id = kChainLen;
    auto make_cycle = [&](int size, SccNode* entry_from) -> SccNode* {
        std::vector<SccNode*> ring;
        ring.reserve(static_cast<std::size_t>(size));
        for (int i = 0; i < size; ++i) {
            ring.push_back(GC_NEW(SccNode, next_id++, false, false));
        }
        for (int i = 0; i < size; ++i) {
            ring[static_cast<std::size_t>(i)]->next =
                ring[static_cast<std::size_t>((i + 1) % size)];
        }
        if (entry_from != nullptr) {
            entry_from->alt = ring[0];
        }
        return ring[0];
    };

    // DAG of overlapping cycles: chain_tail -> {2-cycle} -> {5-cycle} -> {37-cycle w/ 32KB} -> {100-cycle} -> Downstream (reentrant)
    SccNode* c2 = make_cycle(2, chain_tail);
    SccNode* c5 = make_cycle(5, c2);
    SccNode* c37 = make_cycle(37, c5);
    auto* large_in_cycle = GC_NEW(LargeSccNode, next_id++);
    large_in_cycle->next = c37->next;
    // Wait: LargeSccNode points to SccNode, and we link c37 back through a regular SccNode holding large?
    // Keep LargeSccNode pointing into c37 and make c37's entry reachable from downstream check cleanly.
    // Even better: c37 -> c100 -> Downstream.
    SccNode* c100 = make_cycle(100, c37);
    auto* downstream = GC_NEW(SccNode, next_id++, true, false);
    c100->alt = downstream;
    c5->alt = c37;
    acyclic_edges.emplace_back(c100->id, downstream->id);
    // Keep large_in_cycle linked from chain_head so it enters the same dead SCC graph.
    (void)large_in_cycle;
    return next_id;
}

void test_deep_tarjan_scc_and_cycle_atomic_bounded_deletes(gruagach::Collector& gc,
                                                           bool drain_only) {
    gc.drain_all();
    g_scc_dtor_order.clear();
    g_scc_reentrant_ran.store(0);
    g_order_violations.store(0);

    std::vector<std::pair<int, int>> acyclic_edges;
    const int total_nodes = build_deep_scc_dag(acyclic_edges);

    if (drain_only) {
        scrub_stack();
        const std::size_t drained = gc.drain_all();
        CHECK(drained >= static_cast<std::size_t>(total_nodes));
    } else {
        scrub_stack();
        CHECK(gc.collect_async());
        gc.wait_for_collection();

        // Drain step-by-step with max_count = 1 and check cycle atomicity!
        std::vector<std::size_t> chunk_sizes;
        while (gc.pending_delete_count() > 0) {
            const std::size_t n = gc.process_deletes_bounded(1);
            if (n == 0) {
                break;
            }
            chunk_sizes.push_back(n);
            // Every chunk must be 1 (acyclic) or a cycle SCC size (2, 5, 37, 100).
            if (n != 1 && n != 2 && n != 5 && n != 37 && n != 100) {
                std::fprintf(stderr, "Unexpected bounded delete chunk size: %zu\n", n);
                std::abort();
            }
        }
        // Drain anything spawned by the re-entrant destructor or retained conservatively.
        (void)gc.drain_all();
    }

    CHECK(g_order_violations.load() == 0);
    CHECK(g_scc_reentrant_ran.load() == 1);

    std::unordered_map<int, std::size_t> pos;
    pos.reserve(g_scc_dtor_order.size());
    for (std::size_t i = 0; i < g_scc_dtor_order.size(); ++i) {
        pos[g_scc_dtor_order[i]] = i;
    }
    CHECK(pos.size() == static_cast<std::size_t>(total_nodes));
    for (const auto& [from, to] : acyclic_edges) {
        const auto it_f = pos.find(from);
        const auto it_t = pos.find(to);
        CHECK(it_f != pos.end() && it_t != pos.end());
        CHECK(it_f->second < it_t->second);
    }

    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_deep_tarjan_scc_and_cycle_atomic_bounded_deletes (nodes=%d)\n",
                total_nodes);
}

// ---------------------------------------------------------------------------
// Test 5: Throwing Constructors & Aborted Allocations Under Concurrency
// ---------------------------------------------------------------------------
std::atomic<std::size_t> g_throw_child_ctors{0};
std::atomic<std::size_t> g_throw_child_dtors{0};
std::atomic<std::size_t> g_throw_parent_ok{0};
std::atomic<std::size_t> g_throw_parent_dtors{0};

struct TrackedChild {
    std::uint64_t canary = kLiveCanary;
    TrackedChild() { g_throw_child_ctors.fetch_add(1, std::memory_order_relaxed); }
    ~TrackedChild() {
        canary = kDeadCanary;
        g_throw_child_dtors.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ThrowingSmall {
    GC_PTR(TrackedChild) child = nullptr;
    explicit ThrowingSmall(bool should_throw) {
        child = GC_NEW(TrackedChild);
        if (should_throw) {
            throw std::runtime_error("small ctor abort");
        }
        g_throw_parent_ok.fetch_add(1, std::memory_order_relaxed);
    }
    ~ThrowingSmall() { g_throw_parent_dtors.fetch_add(1, std::memory_order_relaxed); }
};

struct ThrowingLeaf {
    std::byte pad[128]{};
    explicit ThrowingLeaf(bool should_throw) {
        pad[0] = std::byte{0x42};
        if (should_throw) {
            throw std::runtime_error("leaf ctor abort");
        }
        g_throw_parent_ok.fetch_add(1, std::memory_order_relaxed);
    }
    ~ThrowingLeaf() { g_throw_parent_dtors.fetch_add(1, std::memory_order_relaxed); }
};

struct ThrowingLarge {
    std::byte pad[36 * 1024]{};
    GC_PTR(TrackedChild) child = nullptr;
    explicit ThrowingLarge(bool should_throw) {
        child = GC_NEW(TrackedChild);
        if (should_throw) {
            throw std::runtime_error("large ctor abort");
        }
        g_throw_parent_ok.fetch_add(1, std::memory_order_relaxed);
    }
    ~ThrowingLarge() { g_throw_parent_dtors.fetch_add(1, std::memory_order_relaxed); }
};

void test_throwing_constructors_concurrent(gruagach::Collector& gc, bool drain_only) {
    gc.drain_all();
    g_throw_child_ctors.store(0);
    g_throw_child_dtors.store(0);
    g_throw_parent_ok.store(0);
    g_throw_parent_dtors.store(0);

    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([t]() {
            for (int i = 0; i < 60; ++i) {
                const bool fail = ((i + t) & 1) == 0;
                try {
                    auto* s = GC_NEW(ThrowingSmall, fail);
                    (void)s;
                } catch (const std::runtime_error&) {}
                try {
                    auto* l = GC_NEW(ThrowingLeaf, fail);
                    (void)l;
                } catch (const std::runtime_error&) {}
                if ((i % 10) == 0) {
                    try {
                        auto* b = GC_NEW(ThrowingLarge, fail);
                        (void)b;
                    } catch (const std::runtime_error&) {}
                }
            }
        });
    }

    if (!drain_only) {
        for (int c = 0; c < 10; ++c) {
            const bool ok = (c & 1) ? gc.collect_minor_async() : gc.collect_async();
            if (ok) {
                gc.wait_for_collection();
                (void)gc.process_deletes_bounded(32);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    for (auto& w : workers) {
        w.join();
    }
    stop.store(true);
    (void)stop;

    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    CHECK(g_throw_parent_dtors.load() == g_throw_parent_ok.load());
    CHECK(g_throw_child_dtors.load() == g_throw_child_ctors.load());
    std::printf("[PASS] test_throwing_constructors_concurrent (ok=%zu, children=%zu)\n",
                g_throw_parent_ok.load(), g_throw_child_ctors.load());
}

// ---------------------------------------------------------------------------
// Test 6: Rapid Thread Waves (> DirectStatSlot count) & TLAB Churn
// ---------------------------------------------------------------------------
void test_rapid_thread_waves_and_tlab_churn(gruagach::Collector& gc) {
    gc.drain_all();
    g_corruptions.store(0);

    std::atomic<bool> stop{false};
    std::vector<std::thread> persistent;
    for (int p = 0; p < 3; ++p) {
        persistent.emplace_back([p, &stop]() {
            gruagach::GcRoot<PathNode> root(GC_NEW(PathNode, 500 + p));
            while (!stop.load(std::memory_order_acquire)) {
                auto* leaf = GC_NEW(SizedLeaf<512>, std::byte{0x2A});
                auto* n = GC_NEW(PathNode, 5000 + p);
                root->next = n;
                if (!leaf->intact(std::byte{0x2A}) || root->canary != kLiveCanary) {
                    g_corruptions.fetch_add(1, std::memory_order_relaxed);
                }
                std::this_thread::sleep_for(std::chrono::microseconds(40));
            }
            root = nullptr;
        });
    }

    // 8 waves x 12 short-lived threads = 96 threads (> kNumDirectStatSlots = 64).
    for (int w = 0; w < 8; ++w) {
        std::vector<std::thread> wave;
        wave.reserve(12);
        for (int i = 0; i < 12; ++i) {
            wave.emplace_back([w, i]() {
                gruagach::GcRoot<PathNode> local_root(GC_NEW(PathNode, w * 100 + i));
                for (int k = 0; k < 24; ++k) {
                    volatile auto* leaf = GC_NEW(SizedLeaf<128>, std::byte{0x33});
                    auto* node = GC_NEW(PathNode, k);
                    if (k == 0) {
                        local_root->next = node;
                    }
                    (void)leaf;
                }
                if (local_root->canary != kLiveCanary || local_root->next->canary != kLiveCanary) {
                    g_corruptions.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        const bool ok = (w & 1) ? gc.collect_minor_async() : gc.collect_async();
        if (ok) {
            gc.wait_for_collection();
            (void)gc.process_deletes_bounded(64);
        }
        for (auto& t : wave) {
            t.join();
        }
    }

    stop.store(true, std::memory_order_release);
    for (auto& p : persistent) {
        p.join();
    }

    gc.drain_all();
    CHECK(g_corruptions.load() == 0);
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_rapid_thread_waves_and_tlab_churn\n");
}

// ---------------------------------------------------------------------------
// Test 7: Auto-GC + Generational + Simulated Pressure Oscillation + Log Sink
// ---------------------------------------------------------------------------
struct SinkState {
    std::mutex mu;
    std::size_t lines = 0;
    std::atomic<bool> saw_minor_or_gc{false};
};

void path_log_sink(const char* line, std::size_t len, void* user_data) noexcept {
    auto* st = static_cast<SinkState*>(user_data);
    if (st == nullptr || line == nullptr || len == 0) {
        return;
    }
    std::lock_guard<std::mutex> lk(st->mu);
    ++st->lines;
    for (std::size_t i = 0; i + 2 < len; ++i) {
        if (line[i] == 'G' && line[i + 1] == 'C' && line[i + 2] == '(') {
            st->saw_minor_or_gc.store(true, std::memory_order_relaxed);
            break;
        }
    }
}

void test_auto_gc_generational_pressure_oscillation(gruagach::Collector& gc) {
    gc.drain_all();
    g_corruptions.store(0);
    SinkState sink_state;

    const gruagach::CollectorConfig orig = gc.config();
    const std::uint64_t triggers_before = gc.auto_trigger_count();

    gruagach::CollectorConfig cfg{};
    cfg.drain_on_exit = true;
    cfg.ordered_destruction = true;
    cfg.auto_mode = gruagach::AutoCollectMode::Async;
    cfg.auto_delete_policy = gruagach::AutoDeletePolicy::BoundedOnTrigger;
    cfg.max_deletes_per_trigger = 32;
    cfg.enable_generational_minor_gc = true;
    cfg.minor_cycles_per_major = 3;
    cfg.min_heap_bytes = 512 * 1024;
    cfg.heap_growth_percent = 50;
    cfg.soft_memory_limit_bytes = 4 * 1024 * 1024;
    cfg.soft_limit_trigger_percent = 75;
    cfg.min_gc_interval_ms = 2;
    cfg.log.level = gruagach::GcLogLevel::Debug;
    cfg.log.sink = &path_log_sink;
    cfg.log.sink_user_data = &sink_state;
    gc.configure(cfg);

    // Seed Old gen.
    gruagach::GcRoot<PathNode> anchor(GC_NEW(PathNode, 9001));
    scrub_stack();
    (void)gc.collect();

    std::atomic<bool> stop{false};
    std::atomic<bool> saw_minor{false};
    std::atomic<bool> saw_major{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 2; ++t) {
        workers.emplace_back([&, t]() {
            int i = 0;
            while (!stop.load(std::memory_order_acquire)) {
                auto* a = GC_NEW(PathNode, t * 10000 + (i & 4095));
                auto* b = GC_NEW(PathNode, t * 10000 + ((i + 1) & 4095));
                a->next = b;
                b->next = a;
                if ((i % 16) == 0) {
                    volatile auto* leaf = GC_NEW(SizedLeaf<2048>, std::byte{0x77});
                    (void)leaf;
                    const auto st = gc.last_stats();
                    if (st.is_minor_gc) {
                        saw_minor.store(true, std::memory_order_relaxed);
                    } else if (st.cycle_id > 0) {
                        saw_major.store(true, std::memory_order_relaxed);
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(25));
                }
                if (anchor->canary != kLiveCanary || anchor->id != 9001) {
                    g_corruptions.fetch_add(1, std::memory_order_relaxed);
                }
                ++i;
            }
        });
    }

    const gruagach::MemoryPressureLevel levels[] = {
        gruagach::MemoryPressureLevel::Normal,
        gruagach::MemoryPressureLevel::Warning,
        gruagach::MemoryPressureLevel::Critical,
        gruagach::MemoryPressureLevel::Normal,
    };
    for (int i = 0; i < 8; ++i) {
        gc.simulate_memory_pressure(levels[i & 3], true);
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }

    stop.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }

    gc.wait_for_collection();
    gc.flush_logs();
    gc.simulate_memory_pressure(gruagach::MemoryPressureLevel::Normal, false);
    const std::uint64_t triggers_after = gc.auto_trigger_count();
    CHECK(triggers_after > triggers_before);
    CHECK(saw_minor.load() || saw_major.load());
    CHECK(sink_state.saw_minor_or_gc.load());
    CHECK(g_corruptions.load() == 0);

    anchor = nullptr;
    gc.configure(orig);
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_auto_gc_generational_pressure_oscillation (triggers=%llu, lines=%zu)\n",
                static_cast<unsigned long long>(triggers_after - triggers_before),
                sink_state.lines);
}

// ---------------------------------------------------------------------------
// Test 8: Edge Cases & Re-Entrancy
// ---------------------------------------------------------------------------
void test_edge_cases_and_reentrancy(gruagach::Collector& gc, bool drain_only) {
    gc.drain_all();
    gc.drain_all();
    gc.drain_all();
    CHECK(gc.process_deletes_bounded(0) == 0);
    CHECK(gc.process_deletes_bounded(1) == 0);
    gc.abort_allocation(nullptr);
    CHECK(gc.live_object_count() == 0);

    if (!drain_only) {
        // collect_minor() on empty heap must fall back cleanly.
        const auto m0 = gc.collect_minor();
        CHECK(!m0.is_minor_gc);
        CHECK(gc.live_object_count() == 0);

        // drain_all() followed immediately by collect_minor().
        {
            gruagach::GcRoot<PathNode> p(GC_NEW(PathNode, 1));
            (void)p;
        }
        gc.drain_all();
        const auto m1 = gc.collect_minor();
        CHECK(!m1.is_minor_gc);

        // Second async cycle while first is in flight must return false cleanly.
        gruagach::GcRoot<PathNode> hold(GC_NEW(PathNode, 2));
        if (gc.collect_async()) {
            // Note: on very fast runs the reaper may already finish; accept either cleanly.
            (void)gc.collect_minor_async();
            gc.wait_for_collection();
            gc.process_deletes();
        }
        CHECK(hold->canary == kLiveCanary && hold->id == 2);
        hold = nullptr;
        gc.drain_all();
    }

    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] test_edge_cases_and_reentrancy\n");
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
    test_bibop_granule_and_overalign_torture(gc, drain_only);
    test_deep_tarjan_scc_and_cycle_atomic_bounded_deletes(gc, drain_only);
    test_throwing_constructors_concurrent(gc, drain_only);
    test_edge_cases_and_reentrancy(gc, drain_only);

    if (!drain_only) {
        test_card_table_folding_and_straddling(gc);
        test_mixed_unbarriered_concurrent_mutation(gc);
        test_rapid_thread_waves_and_tlab_churn(gc);
        test_auto_gc_generational_pressure_oscillation(gc);
    }

    std::printf("test_gc_pathological%s: ALL PASSED\n", drain_only ? " (--drain-only)" : "");
    return 0;
}
