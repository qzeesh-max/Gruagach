#include "gruagach/annotations.hpp"
#include "gruagach/reflection.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <vector>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

struct Target {
    int id = 0;
};

using TargetPtr = Target*;

struct BaseA {
    int tag_a = 1;
    GC_MANAGED Target* ptr_a = nullptr;
};

struct BaseB {
    int tag_b = 2;
    GC_PTR(Target) ptr_b;
    Target* ignored_b = nullptr;
};

struct MultiDerived : BaseA, BaseB {
    GC_MANAGED TargetPtr aliased_ptr = nullptr;
    GC_MANAGED const Target* const_ptr = nullptr;
    GC_PTR(void) opaque_ptr;
};

struct VBase {
    GC_MANAGED Target* vbase_ptr = nullptr;
};

struct VDerived : virtual VBase {
    GC_MANAGED Target* own_ptr = nullptr;
};

struct SubLeaf {
    GC_PTR(Target) leaf;
    int* ignored = nullptr;
};

struct SubContainer {
    GC_MANAGED Target* direct = nullptr;
    std::vector<SubLeaf> nested_vec;
    std::optional<SubLeaf> nested_opt;
};

struct ArrayAndUnionHolder {
    unsigned bit_a : 3 = 0;
    unsigned bit_b : 5 = 0;
    union {
        int as_int;
        void* as_ptr;
    } raw_union{};
    GC_MANAGED Target* grid[2][3]{};
    GC_MANAGED std::array<Target*, 4> arr_raw{};
    std::array<std::array<GC_PTR(Target), 2>, 2> nested_smart_arr{};
    std::vector<SubContainer> vec_of_structs;
    std::optional<SubContainer> opt_of_struct;
    std::vector<int> plain_ints;
    std::optional<int> plain_opt;
    GC_MANAGED int not_a_pointer = 0;
    GC_MANAGED std::atomic<int> atomic_int{0};
    GC_MANAGED std::array<int, 3> int_arr{};
};

struct PolyBase {
    virtual ~PolyBase() = default;
    int base_val = 10;
};

struct PolyDerived : PolyBase {
    int derived_val = 20;
};

// Const-qualified alias test
using ConstTargetPtr = const Target*;
struct AliasStruct {
    GC_MANAGED ConstTargetPtr p = nullptr;
    GC_MANAGED Target* fixed[2]{};
};

// Ensures scanning skips empty vectors, empty optionals, and nullptr fields cleanly.
void test_empty_and_null_fields() {
    ArrayAndUnionHolder h{};
    std::vector<const void*> seen;
    auto emit = [](const void* ptr, void* ctx) noexcept {
        static_cast<std::vector<const void*>*>(ctx)->push_back(ptr);
    };
    gruagach::detail::scan_object_by_desc<ArrayAndUnionHolder>(&h, emit, &seen);
    CHECK(seen.empty());
}

void test_multiple_inheritance_and_aliases() {
    const auto& desc = gruagach::descriptor_of<MultiDerived>();
    CHECK(desc.ptr_offset_count == 5);  // ptr_a, ptr_b, aliased_ptr, const_ptr, opaque_ptr
    CHECK(desc.dyn_field_count == 0);
    CHECK(!desc.conservative_scan);

    Target a{1}, b{2}, c{3}, d{4}, e{5}, ignored{6};
    MultiDerived obj{};
    obj.ptr_a = &a;
    obj.ptr_b = &b;
    obj.ignored_b = &ignored;
    obj.aliased_ptr = &c;
    obj.const_ptr = &d;
    obj.opaque_ptr = &e;

    std::vector<const void*> seen;
    auto emit = [](const void* ptr, void* ctx) noexcept {
        static_cast<std::vector<const void*>*>(ctx)->push_back(ptr);
    };
    gruagach::detail::scan_object_by_desc<MultiDerived>(&obj, emit, &seen);
    CHECK(seen.size() == 5);

    auto has = [&](const void* p) {
        for (const void* v : seen) {
            if (v == p) return true;
        }
        return false;
    };
    CHECK(has(&a) && has(&b) && has(&c) && has(&d) && has(&e));
    CHECK(!has(&ignored));
}

void test_virtual_base_skipped() {
    const auto& desc = gruagach::descriptor_of<VDerived>();
    // Virtual base is skipped; only own_ptr is recorded directly.
    CHECK(desc.ptr_offset_count == 1);
    Target t_own{1}, t_vb{2};
    VDerived vd{};
    vd.own_ptr = &t_own;
    vd.vbase_ptr = &t_vb;

    std::vector<const void*> seen;
    auto emit = [](const void* ptr, void* ctx) noexcept {
        static_cast<std::vector<const void*>*>(ctx)->push_back(ptr);
    };
    gruagach::detail::scan_object_by_desc<VDerived>(&vd, emit, &seen);
    CHECK(seen.size() == 1 && seen[0] == &t_own);
}

void test_arrays_and_nested_containers() {
    const auto& desc = gruagach::descriptor_of<ArrayAndUnionHolder>();
    // grid (2*3=6) + arr_raw (4) + nested_smart_arr (2*2=4) = 14
    CHECK(desc.ptr_offset_count == 14);
    // vec_of_structs + opt_of_struct = 2
    CHECK(desc.dyn_field_count == 2);

    Target targets[20]{};
    for (int i = 0; i < 20; ++i) {
        targets[i].id = i;
    }
    int ignored_int = 99;

    ArrayAndUnionHolder h{};
    h.bit_a = 5;
    h.bit_b = 17;
    h.raw_union.as_ptr = &targets[19];
    h.grid[0][0] = &targets[0];
    h.grid[1][2] = &targets[1];
    h.arr_raw[3] = &targets[2];
    h.nested_smart_arr[0][1] = &targets[3];
    h.nested_smart_arr[1][0] = &targets[4];

    SubContainer sc1{};
    sc1.direct = &targets[5];
    sc1.nested_vec.push_back(SubLeaf{GC_PTR(Target)(&targets[6]), &ignored_int});
    sc1.nested_opt = SubLeaf{GC_PTR(Target)(&targets[7]), &ignored_int};
    h.vec_of_structs.push_back(sc1);

    SubContainer sc2{};
    sc2.direct = &targets[8];
    sc2.nested_vec.push_back(SubLeaf{GC_PTR(Target)(&targets[9]), &ignored_int});
    // sc2.nested_opt left empty
    h.opt_of_struct = sc2;

    std::vector<const void*> seen;
    auto emit = [](const void* ptr, void* ctx) noexcept {
        static_cast<std::vector<const void*>*>(ctx)->push_back(ptr);
    };
    gruagach::detail::scan_object_by_desc<ArrayAndUnionHolder>(&h, emit, &seen);
    CHECK(seen.size() == 10);

    auto has = [&](const void* p) {
        for (const void* v : seen) {
            if (v == p) return true;
        }
        return false;
    };
    for (int i = 0; i < 10; ++i) {
        CHECK(has(&targets[i]));
    }
    CHECK(!has(&targets[19]));
    CHECK(!has(&ignored_int));
}

void test_gc_ptr_operators_and_untyped() {
    PolyDerived d{};
    GC_PTR(PolyDerived) pd(&d);
    GC_PTR(PolyBase) pb(pd);  // converting ctor
    CHECK(static_cast<bool>(pb));
    CHECK(pb.get() == static_cast<PolyBase*>(&d));
    CHECK(pb->base_val == 10);
    CHECK((*pb).base_val == 10);
    CHECK(pb == static_cast<PolyBase*>(&d));
    CHECK(pd != nullptr);

    GC_PTR(PolyBase) pb2;
    CHECK(!static_cast<bool>(pb2));
    CHECK(pb2 == nullptr);
    pb2 = pd;  // converting assign
    CHECK(pb2 == pb);
    CHECK((pb2 <=> pb) == std::strong_ordering::equal);

    PolyBase* raw = pb2;  // implicit conversion
    CHECK(raw == &d);

    pb2 = static_cast<PolyBase*>(nullptr);
    CHECK(pb2 == nullptr);
    pb2 = nullptr;
    CHECK(!pb2);

    const auto& alias_desc = gruagach::descriptor_of<AliasStruct>();
    CHECK(alias_desc.ptr_offset_count == 3);

    const auto& untyped = gruagach::untyped_descriptor();
    CHECK(untyped.conservative_scan);
    CHECK(untyped.destroy == nullptr);
    CHECK(untyped.ptr_offset_count == 0);
    CHECK(untyped.dyn_field_count == 0);
    CHECK(std::string_view(untyped.name) == "<untyped>");
}

void test_compile_time_predicates() {
    static_assert(gruagach::detail::type_contains_managed_fields(^^SubContainer));
    static_assert(gruagach::detail::type_contains_managed_fields(^^ArrayAndUnionHolder));
    static_assert(gruagach::detail::type_contains_managed_fields(^^MultiDerived));
    static_assert(gruagach::detail::type_contains_managed_fields(^^AliasStruct));
    static_assert(!gruagach::detail::type_contains_managed_fields(^^Target));
    static_assert(!gruagach::detail::type_contains_managed_fields(^^int));
    static_assert(!gruagach::detail::type_contains_managed_fields(^^std::vector<int>));
    static_assert(!gruagach::detail::type_contains_managed_fields(^^std::optional<int>));
}

}  // namespace

int main() {
    test_compile_time_predicates();
    test_empty_and_null_fields();
    test_multiple_inheritance_and_aliases();
    test_virtual_base_skipped();
    test_arrays_and_nested_containers();
    test_gc_ptr_operators_and_untyped();
    std::printf("test_reflection_complex PASSED\n");
    return 0;
}
