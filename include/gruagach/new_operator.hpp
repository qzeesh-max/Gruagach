#pragma once

#include "gruagach/annotations.hpp"
#include "gruagach/collector.hpp"
#include "gruagach/reflection.hpp"

#include <concepts>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace gruagach {

// Typed tag structure allowing operator new to discover the full C++26
// reflected layout descriptor for T at compile time.
template <typename T>
struct Tag {
    using value_type = T;
};

template <typename T>
inline constexpr Tag<T> gc_tag{};

// Untyped tag for conservative fallback allocations.
struct UntypedTag {};

inline constexpr UntypedTag gc_untyped{};

}  // namespace gruagach

template <typename T>
inline void* operator new(std::size_t size, gruagach::Tag<T>) {
    void* p = gruagach::Collector::instance().allocate(
        size, alignof(T), &gruagach::descriptor_of<T>());
    if (!p) {
        throw std::bad_alloc{};
    }
    return p;
}

template <typename T>
inline void* operator new(std::size_t size, std::align_val_t al, gruagach::Tag<T>) {
    void* p = gruagach::Collector::instance().allocate(
        size, static_cast<std::size_t>(al), &gruagach::descriptor_of<T>());
    if (!p) {
        throw std::bad_alloc{};
    }
    return p;
}

template <typename T>
inline void operator delete(void* ptr, gruagach::Tag<T>) noexcept {
    gruagach::Collector::instance().abort_allocation(ptr);
}

template <typename T>
inline void operator delete(void* ptr, std::align_val_t, gruagach::Tag<T>) noexcept {
    gruagach::Collector::instance().abort_allocation(ptr);
}

inline void* operator new(std::size_t size, gruagach::UntypedTag) {
    void* p = gruagach::Collector::instance().allocate(
        size, alignof(std::max_align_t), &gruagach::untyped_descriptor());
    if (!p) {
        throw std::bad_alloc{};
    }
    return p;
}

inline void* operator new(std::size_t size, std::align_val_t al, gruagach::UntypedTag) {
    void* p = gruagach::Collector::instance().allocate(
        size, static_cast<std::size_t>(al), &gruagach::untyped_descriptor());
    if (!p) {
        throw std::bad_alloc{};
    }
    return p;
}

inline void operator delete(void* ptr, gruagach::UntypedTag) noexcept {
    gruagach::Collector::instance().abort_allocation(ptr);
}

inline void operator delete(void* ptr, std::align_val_t, gruagach::UntypedTag) noexcept {
    gruagach::Collector::instance().abort_allocation(ptr);
}

namespace gruagach {

// Non-templated CRTP mixin powered by C++23/26 explicit object parameters
// ("deducing this"). Derived types inherit zero template boilerplate and do
// not hide global operator new / operator delete overloads.
struct Collectable {
    template <typename Self>
    [[nodiscard]] const TypeDescriptor& gc_descriptor(this const Self&) noexcept {
        return descriptor_of<std::remove_cvref_t<Self>>();
    }

    template <typename Self>
    [[nodiscard]] const char* gc_type_name(this const Self& self) noexcept {
        return self.gc_descriptor().name;
    }

    template <typename Self>
    [[nodiscard]] GcPtr<std::remove_cvref_t<Self>> gc_ptr(this Self& self) noexcept {
        return GcPtr<std::remove_cvref_t<Self>>(&self);
    }

    template <typename Self>
        requires std::copy_constructible<std::remove_cvref_t<Self>>
    [[nodiscard]] auto* gc_clone(this const Self& self) {
        using T = std::remove_cvref_t<Self>;
        return new (gc_tag<T>) T(self);
    }

    template <typename Self, typename Fn>
    decltype(auto) gc_tap(this Self&& self, Fn&& fn) {
        std::forward<Fn>(fn)(self);
        return std::forward<Self>(self);
    }
};

}  // namespace gruagach

#define GC_NEW(Type, ...) new (::gruagach::gc_tag<Type>) Type(__VA_ARGS__)
