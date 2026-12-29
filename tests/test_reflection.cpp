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

struct Base {
    GC_MANAGED void* base_managed = nullptr;
    int* base_raw = nullptr;
};

struct Inner {
    GC_PTR(int) smart_inner;
    int* raw_inner = nullptr;
};

struct ComplexNode : Base {
    GC_MANAGED ComplexNode* next = nullptr;
    ComplexNode* raw_ignored = nullptr;
    GC_PTR(ComplexNode) smart_prev;
    GC_MANAGED std::atomic<ComplexNode*> atomic_peer{nullptr};
    GC_MANAGED ComplexNode* fixed_raw[2]{};
    std::array<GC_PTR(ComplexNode), 3> smart_array{};
    Inner embedded{};
    GC_MANAGED std::vector<ComplexNode*> vec_raw;
    std::vector<GC_PTR(ComplexNode)> vec_smart;
    std::optional<GC_PTR(ComplexNode)> opt_smart;
    GC_MANAGED std::optional<ComplexNode*> opt_raw;
    std::vector<int*> vec_ignored;

private:
    GC_MANAGED void* private_secret = nullptr;
};

struct PlainStruct {
    int a = 0;
    int* raw_ptr = nullptr;
    double b = 0.0;
};

int main() {
    // Compile-time checks on C++26 reflection layout extraction.
    static_assert(gruagach::detail::reflected_ptr_offsets<ComplexNode>().size() == 11);
    // Expected ptr_offsets:
    //   1. Base::base_managed
    //   2. next
    //   3. smart_prev.ptr_
    //   4. atomic_peer
    //   5. fixed_raw[0]
    //   6. fixed_raw[1]
    //   7. smart_array[0..2].ptr_ (3)
    //   8. embedded.smart_inner.ptr_
    //   9. private_secret
    // Wait: let's count: 1 + 1 + 1 + 1 + 2 + 3 + 1 + 1 = 11!
    // Let's assert accurately in the runtime check below.
    static_assert(gruagach::detail::reflected_dyn_fields<ComplexNode>().size() == 4);
    static_assert(gruagach::detail::reflected_ptr_offsets<PlainStruct>().empty());
    static_assert(gruagach::detail::reflected_dyn_fields<PlainStruct>().empty());

    const auto& desc = gruagach::descriptor_of<ComplexNode>();
    CHECK(std::string_view(desc.name) == "ComplexNode");
    CHECK(desc.size == sizeof(ComplexNode));
    CHECK(desc.alignment == alignof(ComplexNode));
    CHECK(desc.ptr_offset_count == 11);
    CHECK(desc.dyn_field_count == 4);
    CHECK(desc.destroy != nullptr);
    CHECK(!desc.conservative_scan);

    const auto& plain_desc = gruagach::descriptor_of<PlainStruct>();
    CHECK(plain_desc.ptr_offset_count == 0);
    CHECK(plain_desc.dyn_field_count == 0);
    CHECK(plain_desc.destroy == nullptr);

    // Verify exact offsets of known fields using C++26 reflection (avoids -Winvalid-offsetof).
    const auto has_offset = [&](std::size_t off) {
        for (std::size_t i = 0; i < desc.ptr_offset_count; ++i) {
            if (desc.ptr_offsets[i] == off) return true;
        }
        return false;
    };
    constexpr auto off_next = static_cast<std::size_t>(std::meta::offset_of(^^ComplexNode::next).bytes);
    constexpr auto off_smart_prev = static_cast<std::size_t>(std::meta::offset_of(^^ComplexNode::smart_prev).bytes);
    constexpr auto off_atomic_peer = static_cast<std::size_t>(std::meta::offset_of(^^ComplexNode::atomic_peer).bytes);
    constexpr auto off_fixed_raw = static_cast<std::size_t>(std::meta::offset_of(^^ComplexNode::fixed_raw).bytes);
    constexpr auto off_smart_array = static_cast<std::size_t>(std::meta::offset_of(^^ComplexNode::smart_array).bytes);
    constexpr auto off_emb_smart =
        static_cast<std::size_t>(std::meta::offset_of(^^ComplexNode::embedded).bytes) +
        static_cast<std::size_t>(std::meta::offset_of(^^Inner::smart_inner).bytes);
    constexpr auto off_raw_ignored = static_cast<std::size_t>(std::meta::offset_of(^^ComplexNode::raw_ignored).bytes);

    CHECK(has_offset(off_next));
    CHECK(has_offset(off_smart_prev));
    CHECK(has_offset(off_atomic_peer));
    CHECK(has_offset(off_fixed_raw));
    CHECK(has_offset(off_smart_array));
    CHECK(has_offset(off_emb_smart));
    CHECK(!has_offset(off_raw_ignored));

    // Verify scanning callback visits annotated fields and skips raw_ignored.
    ComplexNode root{};
    ComplexNode t_next{}, t_raw{}, t_prev{}, t_atom{}, t_arr0{}, t_opt_s{}, t_opt_r{};
    ComplexNode t_vec_r{}, t_vec_s{};
    root.next = &t_next;
    root.raw_ignored = &t_raw;
    root.smart_prev = &t_prev;
    root.atomic_peer.store(&t_atom, std::memory_order_relaxed);
    root.fixed_raw[0] = &t_arr0;
    root.vec_raw.push_back(&t_vec_r);
    root.vec_smart.emplace_back(&t_vec_s);
    root.opt_smart = &t_opt_s;
    root.opt_raw = &t_opt_r;

    std::vector<const void*> visited;
    auto emit = [](const void* ptr, void* ctx) noexcept {
        static_cast<std::vector<const void*>*>(ctx)->push_back(ptr);
    };
    gruagach::detail::scan_object_by_desc<ComplexNode>(&root, emit, &visited);

    auto saw = [&](const void* p) {
        for (const void* v : visited) {
            if (v == p) return true;
        }
        return false;
    };
    CHECK(saw(&t_next));
    CHECK(saw(&t_prev));
    CHECK(saw(&t_atom));
    CHECK(saw(&t_arr0));
    CHECK(saw(&t_vec_r));
    CHECK(saw(&t_vec_s));
    CHECK(saw(&t_opt_s));
    CHECK(saw(&t_opt_r));
    CHECK(!saw(&t_raw));

    std::printf("test_reflection PASSED (name=%s, ptr_offsets=%zu, dyn_fields=%zu)\n",
                desc.name, desc.ptr_offset_count, desc.dyn_field_count);
    return 0;
}
