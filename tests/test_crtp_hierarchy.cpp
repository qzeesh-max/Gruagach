#include "gruagach/gruagach.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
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
std::atomic<int> g_base_dtors{0};

struct LeafTarget {
    int id = 0;
    std::uint64_t canary = 0xCAFE12345678BABEULL;
    explicit LeafTarget(int i) : id(i) {}
    ~LeafTarget() {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        canary = 0;
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

// ---------- 1. 5-level deep deducing-this hierarchy ----------

class CrtpL0 : public gruagach::Collectable {
public:
    virtual ~CrtpL0() { g_base_dtors.fetch_add(1, std::memory_order_relaxed); }

    template <typename Self>
    auto&& set_l0(this Self&& self, LeafTarget* p) {
        self.l0_priv_ = p;
        return std::forward<Self>(self);
    }

    template <typename Self>
    int leaf_tag_from_base(this const Self& self) {
        return self.tag;
    }

    LeafTarget* l0() const { return l0_priv_; }

private:
    GC_MANAGED LeafTarget* l0_priv_ = nullptr;
};

class CrtpL1 : public CrtpL0 {
protected:
    GC_PTR(LeafTarget) l1_prot_;

public:
    template <typename Self>
    auto&& set_l1(this Self&& self, LeafTarget* p) {
        self.l1_prot_ = p;
        return std::forward<Self>(self);
    }

    LeafTarget* l1() const { return l1_prot_.get(); }
};

class CrtpL2 : public CrtpL1 {
public:
    GC_MANAGED std::atomic<LeafTarget*> l2_atom{nullptr};

    template <typename Self>
    auto&& set_l2(this Self&& self, LeafTarget* p) {
        self.l2_atom.store(p, std::memory_order_release);
        return std::forward<Self>(self);
    }
};

class CrtpL3 : public CrtpL2 {
public:
    std::optional<GC_PTR(LeafTarget)> l3_opt;

    template <typename Self>
    auto&& set_l3(this Self&& self, LeafTarget* p) {
        self.l3_opt = GC_PTR(LeafTarget)(p);
        return std::forward<Self>(self);
    }
};

class CrtpLeaf final : public CrtpL3 {
public:
    std::vector<GC_PTR(LeafTarget)> leaf_vec;
    int tag = 0;
    explicit CrtpLeaf(int t) : tag(t) {}
    ~CrtpLeaf() override {
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

// ---------- 2. 20-level recursive deducing-this chain ----------

template <int Depth>
struct DeepCrtp : DeepCrtp<Depth - 1> {
    int pad = Depth;
};

template <>
struct DeepCrtp<0> : gruagach::Collectable {
    GC_MANAGED LeafTarget* root_ref = nullptr;
    virtual ~DeepCrtp() = default;

    template <typename Self>
    int deep_summary(this const Self& self) {
        return self.pad + (self.own_ref ? self.own_ref->id : 0);
    }
};

struct DeepLeaf final : DeepCrtp<20> {
    GC_PTR(LeafTarget) own_ref;
    ~DeepLeaf() override {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct DeepHolder {
    DeepLeaf embedded;
};

// ---------- 3. Multiple deducing-this mixins with non-zero base offsets ----------

struct MixinA {
    int a_val = 10;
    GC_MANAGED LeafTarget* a_ptr = nullptr;
    virtual ~MixinA() = default;
    virtual int kind_a() const { return a_val; }

    template <typename Self>
    int combined_score(this const Self& self) {
        return self.a_val + self.b_val + self.c_val;
    }
};

struct MixinB {
    int b_val = 20;
    GC_PTR(LeafTarget) b_ptr;
    virtual ~MixinB() = default;
    virtual int kind_b() const { return b_val; }
};

struct MixinC {
    int c_val = 30;
    GC_MANAGED std::atomic<LeafTarget*> c_ptr{nullptr};
    virtual ~MixinC() = default;
    virtual int kind_c() const { return c_val; }
};

struct MultiMixinLeaf final
    : gruagach::Collectable
    , MixinA
    , MixinB
    , MixinC {
    GC_PTR(LeafTarget) leaf_ptr;
    ~MultiMixinLeaf() override {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

// ---------- 4. Private & protected inheritance ----------

struct PrivBase {
    GC_MANAGED LeafTarget* pb_ptr = nullptr;
};

struct ProtBase {
    GC_PTR(LeafTarget) pr_ptr;
};

class PrivChild : private PrivBase {
public:
    void set_pb(LeafTarget* p) { pb_ptr = p; }
    LeafTarget* get_pb() const { return pb_ptr; }
    ~PrivChild() { g_destroyed.fetch_add(1, std::memory_order_relaxed); }
};

class ProtChild : protected ProtBase {
public:
    void set_pr(LeafTarget* p) { pr_ptr = p; }
    LeafTarget* get_pr() const { return pr_ptr.get(); }
    ~ProtChild() { g_destroyed.fetch_add(1, std::memory_order_relaxed); }
};

// ---------- 5. Concrete subclass of Collectable ----------

struct ConcreteBase : gruagach::Collectable {
    GC_MANAGED LeafTarget* base_child = nullptr;
    virtual ~ConcreteBase() = default;
};

struct ConcreteSub final : ConcreteBase {
    GC_PTR(LeafTarget) sub_child;
    ~ConcreteSub() override {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

// ---------- 6. Over-aligned multi-level hierarchy + mid-hierarchy throw ----------

struct alignas(64) AlignedCrtpBase : gruagach::Collectable {
    GC_MANAGED LeafTarget* base_ref = nullptr;
    AlignedCrtpBase() = default;
    virtual ~AlignedCrtpBase() {
        g_base_dtors.fetch_add(1, std::memory_order_relaxed);
    }

    template <typename Self>
    auto&& set_base_ref(this Self&& self, LeafTarget* p) {
        self.base_ref = p;
        return std::forward<Self>(self);
    }
};

struct AlignedCrtpMid : AlignedCrtpBase {
    explicit AlignedCrtpMid(bool fail) {
        if (fail) {
            throw std::runtime_error("mid-hierarchy throw");
        }
    }
};

struct AlignedCrtpLeaf final : AlignedCrtpMid {
    GC_PTR(LeafTarget) leaf_ref;
    explicit AlignedCrtpLeaf(bool fail) : AlignedCrtpMid(fail) {}
    ~AlignedCrtpLeaf() override {
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

[[gnu::noinline]] void scrub_stack() {
    volatile std::uintptr_t buf[512]{};
    asm volatile("" : : "r"(buf) : "memory");
}

[[gnu::noinline]] void test_five_level_crtp(gruagach::Collector& gc) {
    g_destroyed = 0;
    g_base_dtors = 0;
    auto* volatile root = GC_NEW(CrtpLeaf, 42);
    const auto& desc = root->gc_descriptor();
    // l0_priv_, l1_prot_.ptr_, l2_atom = 3 ptr offsets; l3_opt, leaf_vec = 2 dyn fields.
    CHECK(desc.ptr_offset_count == 3);
    CHECK(desc.dyn_field_count == 2);
    CHECK(root->gc_type_name() != nullptr);
    CHECK(root->gc_ptr().get() == root);
    CHECK(root->leaf_tag_from_base() == 42);

    auto& chained = root->set_l0(GC_NEW(LeafTarget, 0))
                        .set_l1(GC_NEW(LeafTarget, 1))
                        .set_l2(GC_NEW(LeafTarget, 2))
                        .set_l3(GC_NEW(LeafTarget, 3))
                        .gc_tap([](CrtpLeaf& self) { CHECK(self.tag == 42); });
    static_assert(std::is_same_v<decltype(chained), CrtpLeaf&>);
    chained.leaf_vec.emplace_back(GC_NEW(LeafTarget, 4));
    scrub_stack();

    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(g_destroyed.load() == 0);
    CHECK(root->l0()->id == 0);
    CHECK(root->l1()->id == 1);
    CHECK(root->l2_atom.load()->id == 2);
    CHECK((*root->l3_opt)->id == 3);
    CHECK(root->leaf_vec[0]->id == 4);
}

[[gnu::noinline]] void test_twenty_level_crtp(gruagach::Collector& gc) {
    static_assert(gruagach::detail::type_contains_managed_fields(^^DeepLeaf));

    g_destroyed = 0;
    auto* volatile leaf = GC_NEW(DeepLeaf);
    CHECK(leaf->gc_descriptor().ptr_offset_count == 2);
    leaf->root_ref = GC_NEW(LeafTarget, 200);
    leaf->own_ref = GC_NEW(LeafTarget, 201);
    CHECK(leaf->deep_summary() == 221);

    auto* volatile vec_owner = GC_NEW(std::vector<DeepHolder>);
    DeepHolder holder{};
    holder.embedded.root_ref = GC_NEW(LeafTarget, 202);
    holder.embedded.own_ref = GC_NEW(LeafTarget, 203);
    vec_owner->push_back(holder);
    // Avoid keeping stack copy of holder's raw pointers alive.
    holder.embedded.root_ref = nullptr;
    holder.embedded.own_ref = nullptr;
    scrub_stack();

    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(leaf->root_ref->id == 200);
    CHECK(leaf->own_ref->id == 201);
    CHECK((*vec_owner)[0].embedded.root_ref->id == 202);
    CHECK((*vec_owner)[0].embedded.own_ref->id == 203);
}

[[gnu::noinline]] void test_multiple_crtp_mixins(gruagach::Collector& gc) {
    g_destroyed = 0;
    auto* obj = GC_NEW(MultiMixinLeaf);
    CHECK(obj->gc_descriptor().ptr_offset_count == 4);
    CHECK(obj->combined_score() == 60);
    obj->a_ptr = GC_NEW(LeafTarget, 10);
    obj->b_ptr = GC_NEW(LeafTarget, 20);
    obj->c_ptr.store(GC_NEW(LeafTarget, 30), std::memory_order_release);
    obj->leaf_ptr = GC_NEW(LeafTarget, 40);

    // Keep ONLY a polymorphic interior pointer to MixinC.
    MixinC* volatile interior = static_cast<MixinC*>(obj);
    CHECK(reinterpret_cast<const std::byte*>(interior) != reinterpret_cast<const std::byte*>(obj));
    obj = nullptr;
    scrub_stack();

    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(interior->c_ptr.load()->id == 30);
    auto* back = dynamic_cast<MultiMixinLeaf*>(interior);
    CHECK(back != nullptr);
    CHECK(back->a_ptr->id == 10);
    CHECK(back->b_ptr->id == 20);
    CHECK(back->leaf_ptr->id == 40);
}

[[gnu::noinline]] void test_private_protected_inheritance(gruagach::Collector& gc) {
    g_destroyed = 0;
    auto* volatile pr = GC_NEW(PrivChild);
    pr->set_pb(GC_NEW(LeafTarget, 50));
    auto* volatile pt = GC_NEW(ProtChild);
    pt->set_pr(GC_NEW(LeafTarget, 60));
    scrub_stack();

    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(pr->get_pb()->id == 50);
    CHECK(pt->get_pr()->id == 60);
}

[[gnu::noinline]] void test_collectable_subclass_and_standard_new(gruagach::Collector& gc) {
    // ConcreteSub inherits deducing-this Collectable via ConcreteBase without slicing.
    g_destroyed = 0;
    auto* volatile sub = GC_NEW(ConcreteSub);
    CHECK(ConcreteBase{}.gc_descriptor().ptr_offset_count == 1);
    CHECK(sub->gc_descriptor().ptr_offset_count == 2);
    sub->base_child = GC_NEW(LeafTarget, 70);
    sub->sub_child = GC_NEW(LeafTarget, 71);
    auto* volatile cloned = sub->gc_clone();
    CHECK(cloned != sub);
    CHECK(cloned->base_child == sub->base_child);
    CHECK(cloned->sub_child == sub->sub_child);
    scrub_stack();

    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(sub->base_child->id == 70);
    CHECK(sub->sub_child->id == 71);
    CHECK(cloned->base_child->id == 70);
    CHECK(cloned->sub_child->id == 71);

    // Standard new/delete and placement new must remain accessible on Collectable subclasses.
    ConcreteSub* heap_sub = new ConcreteSub();
    delete heap_sub;

    alignas(ConcreteSub) std::byte storage[sizeof(ConcreteSub)];
    ConcreteSub* placed = new (storage) ConcreteSub();
    placed->~ConcreteSub();
}

[[gnu::noinline]] void test_aligned_crtp_throw(gruagach::Collector& gc) {
    g_destroyed = 0;
    g_base_dtors = 0;
    bool threw = false;
    try {
        (void)GC_NEW(AlignedCrtpLeaf, true);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    // Base destructor ran exactly once during C++ stack unwinding of mid-hierarchy throw.
    CHECK(g_base_dtors.load() == 1);
    CHECK(g_destroyed.load() == 0);

    // GC must abort the failed allocation without running ~AlignedCrtpLeaf().
    scrub_stack();
    auto st = gc.collect();
    CHECK(st.collected_objects == 0);
    CHECK(g_destroyed.load() == 0);
    CHECK(g_base_dtors.load() == 1);

    // Valid aligned deducing-this object works and keeps its children alive.
    auto* volatile ok = GC_NEW(AlignedCrtpLeaf, false);
    CHECK((reinterpret_cast<std::uintptr_t>(ok) % 64) == 0);
    ok->set_base_ref(GC_NEW(LeafTarget, 80));
    ok->leaf_ref = GC_NEW(LeafTarget, 81);
    scrub_stack();
    CHECK(gc.collect().collected_objects == 0);
    CHECK(ok->base_ref->id == 80 && ok->leaf_ref->id == 81);
}

}  // namespace

int main() {
    g_main_pid = gruagach::current_process_id();
    auto& gc = gruagach::Collector::instance();

    // 1. 5-level CRTP hierarchy
    test_five_level_crtp(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 6);
        CHECK(g_destroyed.load() == 6);
        CHECK(g_base_dtors.load() == 1);
        CHECK(g_wrong_pid.load() == 0);
    }

    // 2. 20-level deep recursive CRTP chain (direct + inside std::vector)
    test_twenty_level_crtp(gc);
    g_destroyed = 0;  // Exclude stack-local `holder` destroyed on helper return.
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 6);
        CHECK(g_destroyed.load() == 6);  // leaf + vec element DeepLeaf + 4 LeafTargets
    }

    // 3. Multiple CRTP mixins + interior polymorphic base root
    test_multiple_crtp_mixins(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 5);
        CHECK(g_destroyed.load() == 5);
    }

    // 4. Private & protected inheritance
    test_private_protected_inheritance(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 4);
        CHECK(g_destroyed.load() == 4);
    }

    // 5. Concrete subclass of Collectable + gc_clone() + standard/placement new
    test_collectable_subclass_and_standard_new(gc);
    g_destroyed = 0;  // Exclude manual delete / placement dtor inside helper.
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 4);
        CHECK(g_destroyed.load() == 4);
    }

    // 6. Over-aligned multi-level CRTP + mid-hierarchy throw
    test_aligned_crtp_throw(gc);
    scrub_stack();
    {
        auto st = gc.collect();
        CHECK(st.collected_objects == 3);
        CHECK(g_destroyed.load() == 3);
    }

    CHECK(g_wrong_pid.load() == 0);
    std::printf("test_crtp_hierarchy PASSED\n");
    return 0;
}
