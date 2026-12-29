#pragma once

#include <compare>
#include <concepts>
#include <cstddef>
#include <type_traits>

namespace gruagach {

namespace detail {

struct ManagedPtrAnnotation {};
inline constexpr ManagedPtrAnnotation managed_ptr_annotation{};

}  // namespace detail

// C++26 reflection annotation marking a data member as a managed pointer holder
// (or container of managed pointers) traced by Gruagach's precise heap scanner.
#define GC_MANAGED [[= ::gruagach::detail::managed_ptr_annotation]]

// Zero-overhead pointer wrapper whose internal pointer member is annotated
// with GC_MANAGED so C++26 reflection discovers it automatically even inside
// containers, arrays, optionals, and nested structs.
template <typename T>
class GcPtr {
public:
    using element_type = T;

    constexpr GcPtr() noexcept = default;
    constexpr GcPtr(std::nullptr_t) noexcept : ptr_(nullptr) {}
    constexpr explicit GcPtr(T* ptr) noexcept : ptr_(ptr) {}

    template <typename U>
        requires std::convertible_to<U*, T*>
    constexpr GcPtr(const GcPtr<U>& other) noexcept : ptr_(other.get()) {}

    constexpr GcPtr(const GcPtr&) noexcept = default;
    constexpr GcPtr(GcPtr&&) noexcept = default;

    constexpr GcPtr& operator=(std::nullptr_t) noexcept {
        ptr_ = nullptr;
        return *this;
    }

    constexpr GcPtr& operator=(T* ptr) noexcept {
        ptr_ = ptr;
        return *this;
    }

    template <typename U>
        requires std::convertible_to<U*, T*>
    constexpr GcPtr& operator=(const GcPtr<U>& other) noexcept {
        ptr_ = other.get();
        return *this;
    }

    constexpr GcPtr& operator=(const GcPtr&) noexcept = default;
    constexpr GcPtr& operator=(GcPtr&&) noexcept = default;

    [[nodiscard]] constexpr T* get() const noexcept { return ptr_; }
    [[nodiscard]] constexpr T* operator->() const noexcept { return ptr_; }

    template <typename U = T>
        requires (!std::is_void_v<U>)
    [[nodiscard]] constexpr U& operator*() const noexcept {
        return *ptr_;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return ptr_ != nullptr;
    }

    [[nodiscard]] constexpr operator T*() const noexcept { return ptr_; }

    friend constexpr bool operator==(const GcPtr& a, const GcPtr& b) noexcept = default;
    friend constexpr auto operator<=>(const GcPtr& a, const GcPtr& b) noexcept = default;

    friend constexpr bool operator==(const GcPtr& a, std::nullptr_t) noexcept {
        return a.ptr_ == nullptr;
    }

    friend constexpr bool operator==(const GcPtr& a, const T* b) noexcept {
        return a.ptr_ == b;
    }

    template <typename U = T>
        requires (!std::is_const_v<U>)
    friend constexpr bool operator==(const GcPtr& a, U* b) noexcept {
        return a.ptr_ == b;
    }

private:
    GC_MANAGED T* ptr_ = nullptr;
};

static_assert(sizeof(GcPtr<int>) == sizeof(int*));
static_assert(sizeof(GcPtr<void>) == sizeof(void*));
static_assert(std::is_standard_layout_v<GcPtr<int>>);

// Type-modifier style macro wrapping GcPtr<T>.
#define GC_PTR(T) ::gruagach::GcPtr<T>

}  // namespace gruagach
