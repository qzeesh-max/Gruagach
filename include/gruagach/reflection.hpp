#pragma once

#include "gruagach/annotations.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <meta>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace gruagach {

using EmitPtrFn = void (*)(const void* ptr, void* ctx) noexcept;
using DynScanFn = void (*)(const void* field_addr, EmitPtrFn emit, void* ctx) noexcept;

struct DynFieldDesc {
    std::size_t offset = 0;
    DynScanFn scan = nullptr;
};

struct TypeDescriptor {
    const char* name = nullptr;
    std::size_t size = 0;
    std::size_t alignment = 0;
    const std::size_t* ptr_offsets = nullptr;
    std::size_t ptr_offset_count = 0;
    const DynFieldDesc* dyn_fields = nullptr;
    std::size_t dyn_field_count = 0;
    void (*destroy)(void* obj) noexcept = nullptr;
    bool conservative_scan = false;
    bool has_unbarriered_ptrs = false;
    bool is_leaf = false;
};

template <typename T>
const TypeDescriptor& descriptor_of() noexcept;

namespace detail {

inline constexpr std::size_t kMaxSaneVectorElements = 64'000'000;

template <typename T>
struct is_gc_ptr_trait : std::false_type {};
template <typename U>
struct is_gc_ptr_trait<GcPtr<U>> : std::true_type {};
template <typename T>
inline constexpr bool is_gc_ptr_v = is_gc_ptr_trait<std::remove_cvref_t<T>>::value;

template <typename T>
struct is_std_vector_trait : std::false_type {};
template <typename U, typename Alloc>
struct is_std_vector_trait<std::vector<U, Alloc>> : std::true_type {};
template <typename T>
inline constexpr bool is_std_vector_v = is_std_vector_trait<std::remove_cvref_t<T>>::value;

template <typename T>
struct is_std_optional_trait : std::false_type {};
template <typename U>
struct is_std_optional_trait<std::optional<U>> : std::true_type {};
template <typename T>
inline constexpr bool is_std_optional_v = is_std_optional_trait<std::remove_cvref_t<T>>::value;

template <typename T>
struct is_std_array_trait : std::false_type {};
template <typename U, std::size_t N>
struct is_std_array_trait<std::array<U, N>> : std::true_type {};
template <typename T>
inline constexpr bool is_std_array_v = is_std_array_trait<std::remove_cvref_t<T>>::value;

consteval bool is_template_instance_of(std::meta::info t, std::meta::info tmpl) {
    t = std::meta::remove_cv(std::meta::dealias(t));
    return std::meta::has_template_arguments(t) && std::meta::template_of(t) == tmpl;
}

consteval bool is_std_vector(std::meta::info t) {
    return is_template_instance_of(t, ^^std::vector);
}

consteval bool is_std_optional(std::meta::info t) {
    return is_template_instance_of(t, ^^std::optional);
}

consteval bool is_std_array(std::meta::info t) {
    return is_template_instance_of(t, ^^std::array);
}

consteval bool is_std_atomic(std::meta::info t) {
    return is_template_instance_of(t, ^^std::atomic);
}

consteval bool is_gc_ptr(std::meta::info t) {
    return is_template_instance_of(t, ^^GcPtr);
}

consteval bool has_managed_annotation(std::meta::info member) {
    return !std::meta::annotations_of_with_type(member, ^^ManagedPtrAnnotation).empty();
}

consteval bool type_contains_managed_fields(std::meta::info t, std::size_t depth = 0) {
    if (depth > 64) return false;
    t = std::meta::remove_cv(std::meta::dealias(t));
    if (is_gc_ptr(t)) return true;
    if (std::meta::is_bounded_array_type(t)) {
        return type_contains_managed_fields(std::meta::remove_extent(t), depth + 1);
    }
    if (is_std_array(t)) {
        auto args = std::meta::template_arguments_of(t);
        return type_contains_managed_fields(args[0], depth + 1);
    }
    if (is_std_vector(t)) {
        auto args = std::meta::template_arguments_of(t);
        return type_contains_managed_fields(args[0], depth + 1);
    }
    if (is_std_optional(t)) {
        auto args = std::meta::template_arguments_of(t);
        return type_contains_managed_fields(args[0], depth + 1);
    }
    if (!std::meta::is_class_type(t) || !std::meta::is_complete_type(t)) return false;

    auto ctx = std::meta::access_context::unchecked();
    for (auto b : std::meta::bases_of(t, ctx)) {
        if (std::meta::is_virtual(b)) continue;
        if (type_contains_managed_fields(std::meta::type_of(b), depth + 1)) return true;
    }
    for (auto m : std::meta::nonstatic_data_members_of(t, ctx)) {
        if (std::meta::is_bit_field(m)) continue;
        auto mtype = std::meta::remove_cv(std::meta::dealias(std::meta::type_of(m)));
        if (has_managed_annotation(m)) {
            if (std::meta::is_pointer_type(mtype)) return true;
            if (is_std_atomic(mtype)) {
                auto args = std::meta::template_arguments_of(mtype);
                if (std::meta::is_pointer_type(std::meta::remove_cv(std::meta::dealias(args[0])))) {
                    return true;
                }
            }
            if (std::meta::is_bounded_array_type(mtype) &&
                std::meta::is_pointer_type(std::meta::remove_all_extents(mtype))) {
                return true;
            }
            if (is_std_array(mtype)) {
                auto args = std::meta::template_arguments_of(mtype);
                if (std::meta::is_pointer_type(std::meta::remove_cv(std::meta::dealias(args[0])))) {
                    return true;
                }
            }
            if (is_std_vector(mtype) || is_std_optional(mtype)) {
                auto args = std::meta::template_arguments_of(mtype);
                if (std::meta::is_pointer_type(std::meta::remove_cv(std::meta::dealias(args[0])))) {
                    return true;
                }
            }
        }
        if (type_contains_managed_fields(mtype, depth + 1)) return true;
    }
    return false;
}

template <typename T>
inline void scan_object_by_desc(const void* obj_addr, EmitPtrFn emit, void* ctx) noexcept {
    const auto& desc = descriptor_of<T>();
    const auto* base = static_cast<const std::byte*>(obj_addr);
    for (std::size_t i = 0; i < desc.ptr_offset_count; ++i) {
        const void* target = nullptr;
        std::memcpy(&target, base + desc.ptr_offsets[i], sizeof(target));
        if (target != nullptr) {
            emit(target, ctx);
        }
    }
    for (std::size_t i = 0; i < desc.dyn_field_count; ++i) {
        desc.dyn_fields[i].scan(base + desc.dyn_fields[i].offset, emit, ctx);
    }
}

template <typename VecT>
inline void scan_vector_field(const void* field_addr, EmitPtrFn emit, void* ctx) noexcept;

template <typename OptT>
inline void scan_optional_field(const void* field_addr, EmitPtrFn emit, void* ctx) noexcept;

template <typename Elem>
inline void scan_element(const Elem& elem, EmitPtrFn emit, void* ctx) noexcept {
    using Raw = std::remove_cv_t<Elem>;
    if constexpr (std::is_pointer_v<Raw>) {
        if (elem != nullptr) {
            emit(static_cast<const void*>(elem), ctx);
        }
    } else if constexpr (is_gc_ptr_v<Raw>) {
        const auto* p = elem.get();
        if (p != nullptr) {
            emit(static_cast<const void*>(p), ctx);
        }
    } else if constexpr (is_std_vector_v<Raw>) {
        scan_vector_field<Raw>(&elem, emit, ctx);
    } else if constexpr (is_std_optional_v<Raw>) {
        scan_optional_field<Raw>(&elem, emit, ctx);
    } else if constexpr (is_std_array_v<Raw> || std::is_bounded_array_v<Raw>) {
        for (const auto& sub : elem) {
            scan_element(sub, emit, ctx);
        }
    } else {
        scan_object_by_desc<Raw>(&elem, emit, ctx);
    }
}

template <typename VecT>
inline void scan_vector_field(const void* field_addr, EmitPtrFn emit, void* ctx) noexcept {
    const auto* vec = static_cast<const VecT*>(field_addr);
    const auto* data = vec->data();
    const std::size_t count = vec->size();
    // Guard against observing a partially updated vector header during a snapshot.
    if (data == nullptr || count == 0 || count > kMaxSaneVectorElements) {
        return;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(data);
    if (addr < 4096) {
        return;
    }
    for (std::size_t i = 0; i < count; ++i) {
        scan_element(data[i], emit, ctx);
    }
}

template <typename OptT>
inline void scan_optional_field(const void* field_addr, EmitPtrFn emit, void* ctx) noexcept {
    const auto* opt = static_cast<const OptT*>(field_addr);
    if (!opt->has_value()) {
        return;
    }
    scan_element(**opt, emit, ctx);
}

consteval void collect_pointer_array_offsets(std::meta::info t,
                                             std::size_t base_off,
                                             std::vector<std::size_t>& ptr_offsets) {
    t = std::meta::remove_cv(std::meta::dealias(t));
    if (std::meta::is_pointer_type(t)) {
        ptr_offsets.push_back(base_off);
        return;
    }
    if (std::meta::is_bounded_array_type(t)) {
        const auto ext = std::meta::extent(t, 0);
        const auto elem = std::meta::remove_extent(t);
        const auto elem_sz = std::meta::size_of(elem);
        for (std::size_t i = 0; i < ext; ++i) {
            collect_pointer_array_offsets(elem, base_off + i * elem_sz, ptr_offsets);
        }
        return;
    }
    if (is_std_array(t)) {
        const auto args = std::meta::template_arguments_of(t);
        const auto elem = std::meta::remove_cv(std::meta::dealias(args[0]));
        const auto ext = std::meta::extract<std::size_t>(args[1]);
        const auto elem_sz = std::meta::size_of(elem);
        for (std::size_t i = 0; i < ext; ++i) {
            collect_pointer_array_offsets(elem, base_off + i * elem_sz, ptr_offsets);
        }
    }
}

consteval void collect_fields(std::meta::info type,
                              std::size_t base_off,
                              std::vector<std::size_t>& ptr_offsets,
                              std::vector<DynFieldDesc>& dyn_fields,
                              bool& has_unbarriered) {
    type = std::meta::remove_cv(std::meta::dealias(type));

    if (std::meta::is_bounded_array_type(type)) {
        const auto ext = std::meta::extent(type, 0);
        if (ext == 0) {
            return;
        }
        const auto elem = std::meta::remove_extent(type);
        std::vector<std::size_t> elem_ptrs;
        std::vector<DynFieldDesc> elem_dyns;
        bool elem_unbarriered = false;
        collect_fields(elem, 0, elem_ptrs, elem_dyns, elem_unbarriered);
        if (elem_ptrs.empty() && elem_dyns.empty()) {
            return;
        }
        if (elem_unbarriered) {
            has_unbarriered = true;
        }
        const auto elem_sz = std::meta::size_of(elem);
        for (std::size_t i = 0; i < ext; ++i) {
            const std::size_t cur = base_off + i * elem_sz;
            for (std::size_t off : elem_ptrs) {
                ptr_offsets.push_back(cur + off);
            }
            for (DynFieldDesc d : elem_dyns) {
                dyn_fields.push_back(DynFieldDesc{cur + d.offset, d.scan});
            }
        }
        return;
    }

    if (is_std_array(type)) {
        const auto args = std::meta::template_arguments_of(type);
        const auto elem = std::meta::remove_cv(std::meta::dealias(args[0]));
        const auto ext = std::meta::extract<std::size_t>(args[1]);
        if (ext == 0) {
            return;
        }
        std::vector<std::size_t> elem_ptrs;
        std::vector<DynFieldDesc> elem_dyns;
        bool elem_unbarriered = false;
        collect_fields(elem, 0, elem_ptrs, elem_dyns, elem_unbarriered);
        if (elem_ptrs.empty() && elem_dyns.empty()) {
            return;
        }
        if (elem_unbarriered) {
            has_unbarriered = true;
        }
        const auto elem_sz = std::meta::size_of(elem);
        for (std::size_t i = 0; i < ext; ++i) {
            const std::size_t cur = base_off + i * elem_sz;
            for (std::size_t off : elem_ptrs) {
                ptr_offsets.push_back(cur + off);
            }
            for (DynFieldDesc d : elem_dyns) {
                dyn_fields.push_back(DynFieldDesc{cur + d.offset, d.scan});
            }
        }
        return;
    }

    if (is_std_vector(type)) {
        const auto args = std::meta::template_arguments_of(type);
        const auto elem = std::meta::remove_cv(std::meta::dealias(args[0]));
        if (is_gc_ptr(elem) || type_contains_managed_fields(elem)) {
            const auto fn = std::meta::substitute(^^scan_vector_field, {type});
            dyn_fields.push_back(DynFieldDesc{base_off, std::meta::extract<DynScanFn>(fn)});
        }
        return;
    }

    if (is_std_optional(type)) {
        const auto args = std::meta::template_arguments_of(type);
        const auto elem = std::meta::remove_cv(std::meta::dealias(args[0]));
        if (is_gc_ptr(elem) || type_contains_managed_fields(elem)) {
            const auto fn = std::meta::substitute(^^scan_optional_field, {type});
            dyn_fields.push_back(DynFieldDesc{base_off, std::meta::extract<DynScanFn>(fn)});
        }
        return;
    }

    if (!std::meta::is_class_type(type) || !std::meta::is_complete_type(type)) {
        return;
    }

    const bool inside_gc_ptr = is_gc_ptr(type);
    const auto ctx = std::meta::access_context::unchecked();

    for (auto b : std::meta::bases_of(type, ctx)) {
        if (std::meta::is_virtual(b)) continue;
        const auto boff = static_cast<std::size_t>(std::meta::offset_of(b).bytes);
        collect_fields(std::meta::type_of(b), base_off + boff, ptr_offsets, dyn_fields,
                       has_unbarriered);
    }

    for (auto m : std::meta::nonstatic_data_members_of(type, ctx)) {
        if (std::meta::is_bit_field(m)) continue;
        const auto moff = base_off + static_cast<std::size_t>(std::meta::offset_of(m).bytes);
        const auto mtype = std::meta::remove_cv(std::meta::dealias(std::meta::type_of(m)));
        const bool annotated = has_managed_annotation(m);

        if (is_std_vector(mtype)) {
            const auto args = std::meta::template_arguments_of(mtype);
            const auto elem = std::meta::remove_cv(std::meta::dealias(args[0]));
            if ((annotated && std::meta::is_pointer_type(elem)) ||
                is_gc_ptr(elem) ||
                type_contains_managed_fields(elem)) {
                const auto fn = std::meta::substitute(^^scan_vector_field, {mtype});
                dyn_fields.push_back(DynFieldDesc{moff, std::meta::extract<DynScanFn>(fn)});
            }
            continue;
        }

        if (is_std_optional(mtype)) {
            const auto args = std::meta::template_arguments_of(mtype);
            const auto elem = std::meta::remove_cv(std::meta::dealias(args[0]));
            if ((annotated && std::meta::is_pointer_type(elem)) ||
                is_gc_ptr(elem) ||
                type_contains_managed_fields(elem)) {
                const auto fn = std::meta::substitute(^^scan_optional_field, {mtype});
                dyn_fields.push_back(DynFieldDesc{moff, std::meta::extract<DynScanFn>(fn)});
            }
            continue;
        }

        if (annotated) {
            if (std::meta::is_pointer_type(mtype)) {
                ptr_offsets.push_back(moff);
                if (!inside_gc_ptr) {
                    has_unbarriered = true;
                }
            } else if (is_std_atomic(mtype)) {
                const auto args = std::meta::template_arguments_of(mtype);
                const auto inner = std::meta::remove_cv(std::meta::dealias(args[0]));
                if (std::meta::is_pointer_type(inner)) {
                    ptr_offsets.push_back(moff);
                    if (!inside_gc_ptr) {
                        has_unbarriered = true;
                    }
                }
            } else if (std::meta::is_bounded_array_type(mtype) || is_std_array(mtype)) {
                const std::size_t before = ptr_offsets.size();
                collect_pointer_array_offsets(mtype, moff, ptr_offsets);
                if (ptr_offsets.size() == before) {
                    collect_fields(mtype, moff, ptr_offsets, dyn_fields, has_unbarriered);
                } else if (!inside_gc_ptr) {
                    has_unbarriered = true;
                }
            } else if (std::meta::is_class_type(mtype)) {
                collect_fields(mtype, moff, ptr_offsets, dyn_fields, has_unbarriered);
            }
        } else {
            collect_fields(mtype, moff, ptr_offsets, dyn_fields, has_unbarriered);
        }
    }
}

template <typename T>
consteval std::span<const std::size_t> reflected_ptr_offsets() {
    std::vector<std::size_t> ptrs;
    std::vector<DynFieldDesc> dyns;
    bool has_unbarriered = false;
    collect_fields(^^T, 0, ptrs, dyns, has_unbarriered);
    return std::define_static_array(ptrs);
}

template <typename T>
consteval std::span<const DynFieldDesc> reflected_dyn_fields() {
    std::vector<std::size_t> ptrs;
    std::vector<DynFieldDesc> dyns;
    bool has_unbarriered = false;
    collect_fields(^^T, 0, ptrs, dyns, has_unbarriered);
    return std::define_static_array(dyns);
}

template <typename T>
consteval bool reflected_has_unbarriered_ptrs() {
    std::vector<std::size_t> ptrs;
    std::vector<DynFieldDesc> dyns;
    bool has_unbarriered = false;
    collect_fields(^^T, 0, ptrs, dyns, has_unbarriered);
    return has_unbarriered;
}

template <typename T>
consteval const char* reflected_type_name() {
    return std::define_static_string(std::meta::display_string_of(^^T));
}

template <typename T>
void destroy_object(void* ptr) noexcept {
    static_cast<T*>(ptr)->~T();
}

}  // namespace detail

template <typename T>
const TypeDescriptor& descriptor_of() noexcept {
    static constexpr auto kPtrOffsets = detail::reflected_ptr_offsets<T>();
    static constexpr auto kDynFields = detail::reflected_dyn_fields<T>();
    static constexpr bool kHasUnbarriered = detail::reflected_has_unbarriered_ptrs<T>();
    static constexpr TypeDescriptor kDescriptor{
        .name = detail::reflected_type_name<T>(),
        .size = sizeof(T),
        .alignment = alignof(T),
        .ptr_offsets = kPtrOffsets.empty() ? nullptr : kPtrOffsets.data(),
        .ptr_offset_count = kPtrOffsets.size(),
        .dyn_fields = kDynFields.empty() ? nullptr : kDynFields.data(),
        .dyn_field_count = kDynFields.size(),
        .destroy = std::is_trivially_destructible_v<T> ? nullptr : &detail::destroy_object<T>,
        .conservative_scan = false,
        .has_unbarriered_ptrs = kHasUnbarriered,
        .is_leaf = (kPtrOffsets.empty() && kDynFields.empty()),
    };
    return kDescriptor;
}

inline const TypeDescriptor& untyped_descriptor() noexcept {
    static constexpr TypeDescriptor kDescriptor{
        .name = "<untyped>",
        .size = 0,
        .alignment = alignof(std::max_align_t),
        .ptr_offsets = nullptr,
        .ptr_offset_count = 0,
        .dyn_fields = nullptr,
        .dyn_field_count = 0,
        .destroy = nullptr,
        .conservative_scan = true,
        .has_unbarriered_ptrs = true,
        .is_leaf = false,
    };
    return kDescriptor;
}

}  // namespace gruagach
