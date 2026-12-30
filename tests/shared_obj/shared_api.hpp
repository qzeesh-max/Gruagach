#pragma once

#include "gruagach/gruagach.hpp"

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#if defined(GC_TEST_SO_BUILD)
#define GC_TEST_SO_API __declspec(dllexport)
#else
#define GC_TEST_SO_API __declspec(dllimport)
#endif
#else
#define GC_TEST_SO_API __attribute__((visibility("default")))
#endif

namespace shared_test {

inline constexpr std::uint64_t kLiveCanary = 0x5348415245444431ULL;
inline constexpr std::uint64_t kDeadCanary = 0xDEAD5348415245ULL;

struct SharedNode {
    std::uint64_t canary = kLiveCanary;
    int id = 0;
    int origin = 0;  // 0=host, 1=linked_dso, 2=dlopen_plugin
    GC_PTR(SharedNode) next = nullptr;
    GC_MANAGED SharedNode* raw_peer = nullptr;

    SharedNode(int i = 0, int org = 0) noexcept : id(i), origin(org) {}
    ~SharedNode() noexcept {
        canary = kDeadCanary;
        if (on_destroy != nullptr) {
            on_destroy(origin);
        }
    }

    using DestroyHook = void (*)(int origin) noexcept;
    static inline DestroyHook on_destroy = nullptr;
};

// Linked shared library (gc_test_shared_module) API.
GC_TEST_SO_API gruagach::Collector* dso_collector_addr() noexcept;
GC_TEST_SO_API const void* dso_card_table_addr() noexcept;
GC_TEST_SO_API SharedNode* dso_make_node(int id) noexcept;
GC_TEST_SO_API void dso_link_old_to_young(SharedNode* old_host_node, int young_id) noexcept;
GC_TEST_SO_API void dso_set_global_root(int id) noexcept;
GC_TEST_SO_API void dso_clear_global_root() noexcept;
GC_TEST_SO_API int dso_get_global_root_id() noexcept;
GC_TEST_SO_API void dso_allocate_garbage(int count, int base_id) noexcept;
GC_TEST_SO_API void* dso_make_secret_node(int val) noexcept;
GC_TEST_SO_API int dso_read_secret_value(const void* p) noexcept;
GC_TEST_SO_API std::size_t dso_secret_destroyed_count() noexcept;
GC_TEST_SO_API void dso_reset_secret_destroyed_count() noexcept;

}  // namespace shared_test
