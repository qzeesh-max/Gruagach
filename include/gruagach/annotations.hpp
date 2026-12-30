#pragma once

#include "gruagach/export.hpp"

#include <atomic>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <type_traits>

namespace gruagach {

namespace detail {

struct ManagedPtrAnnotation {};
inline constexpr ManagedPtrAnnotation managed_ptr_annotation{};

inline constexpr std::size_t kCardShift = 9;              // 512 bytes per card
inline constexpr std::size_t kCardTableSize = 1u << 18;   // 256 KB folded card table
inline constexpr std::size_t kCardTableMask = kCardTableSize - 1u;

extern GRUAGACH_API std::atomic<std::uint8_t> g_card_table[kCardTableSize];

inline void mark_card_for_slot(const void* slot_addr) noexcept {
    const std::size_t idx =
        (reinterpret_cast<std::uintptr_t>(slot_addr) >> kCardShift) & kCardTableMask;
    if (g_card_table[idx].load(std::memory_order_relaxed) == 0) {
        g_card_table[idx].store(1, std::memory_order_relaxed);
    }
}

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
    constexpr explicit GcPtr(T* ptr) noexcept : ptr_(ptr) {
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
    }

    template <typename U>
        requires std::convertible_to<U*, T*>
    constexpr GcPtr(const GcPtr<U>& other) noexcept : ptr_(other.get()) {
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
    }

    constexpr GcPtr(const GcPtr& other) noexcept : ptr_(other.ptr_) {
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
    }

    constexpr GcPtr(GcPtr&& other) noexcept : ptr_(other.ptr_) {
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
    }

    constexpr GcPtr& operator=(std::nullptr_t) noexcept {
        ptr_ = nullptr;
        return *this;
    }

    constexpr GcPtr& operator=(T* ptr) noexcept {
        ptr_ = ptr;
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
        return *this;
    }

    template <typename U>
        requires std::convertible_to<U*, T*>
    constexpr GcPtr& operator=(const GcPtr<U>& other) noexcept {
        ptr_ = other.get();
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
        return *this;
    }

    constexpr GcPtr& operator=(const GcPtr& other) noexcept {
        ptr_ = other.ptr_;
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
        return *this;
    }

    constexpr GcPtr& operator=(GcPtr&& other) noexcept {
        ptr_ = other.ptr_;
        if !consteval {
            if (ptr_ != nullptr) {
                detail::mark_card_for_slot(&ptr_);
            }
        }
        return *this;
    }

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

namespace std {
template <typename T>
struct hash<::gruagach::GcPtr<T>> {
    std::size_t operator()(const ::gruagach::GcPtr<T>& p) const noexcept {
        return std::hash<T*>{}(p.get());
    }
};
}  // namespace std
