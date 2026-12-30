#pragma once

#include "gruagach/export.hpp"

#include <cstddef>
#include <cstdint>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <sys/types.h>
#endif

namespace gruagach {

inline constexpr std::size_t kMaxSnapshotThreads = 256;
inline constexpr std::size_t kMaxSnapshotRegs = 64;
inline constexpr std::size_t kArm64RedZone = 128;

struct ThreadSnapshot {
    std::uintptr_t sp = 0;
    std::uintptr_t stack_lo = 0;
    std::uintptr_t stack_hi = 0;
    std::uint64_t regs[kMaxSnapshotRegs]{};
    std::size_t reg_count = 0;
    bool valid = false;
    bool is_self = false;
};

struct MemoryRange {
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
};

// Pre-allocated session state so snapshotting never allocates on the heap
// inside the stop-the-world window.
struct SnapshotSession {
    ThreadSnapshot snapshots[kMaxSnapshotThreads]{};
    std::size_t count = 0;

#if defined(__APPLE__)
    mach_port_t self_port = MACH_PORT_NULL;
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t thread_count = 0;
    bool suspended[kMaxSnapshotThreads]{};
    std::uintptr_t cached_stack_lo[kMaxSnapshotThreads]{};
    std::uintptr_t cached_stack_hi[kMaxSnapshotThreads]{};
    bool cached_has_stack[kMaxSnapshotThreads]{};
#elif defined(__linux__)
    pid_t self_tid = 0;
    pid_t tids[kMaxSnapshotThreads]{};
    std::size_t tid_count = 0;
    std::size_t expected_acks = 0;
#elif defined(_WIN32)
    std::uint32_t self_tid = 0;
    void* thread_handles[kMaxSnapshotThreads]{};
    std::size_t handle_count = 0;
#endif
};

// Suspends all peer threads, captures their register states and stack bounds
// (plus the calling thread via setjmp), keeping libpthread calls outside the
// suspended window to avoid deadlocks with thread_suspend + fork().
GRUAGACH_API void prepare_and_suspend(SnapshotSession& session,
                                      std::uintptr_t self_sp_floor = 0) noexcept;

// Resumes all suspended peer threads as quickly as possible and releases
// kernel resources after the parent returns from fork().
GRUAGACH_API void resume_and_cleanup(SnapshotSession& session) noexcept;

// Discovers writable DATA/BSS/common ranges of the main executable image and
// loaded user shared objects (skipping system libs and Gruagach itself).
GRUAGACH_API std::size_t discover_global_ranges(MemoryRange* out, std::size_t max_ranges) noexcept;

// Discovers writable DATA/BSS/common ranges of the specific module containing addr_in_module.
GRUAGACH_API std::size_t discover_module_global_ranges(const void* addr_in_module,
                                                       MemoryRange* out,
                                                       std::size_t max_ranges) noexcept;

// Caches the calling thread's stack bounds in a lock-free registry on Linux so
// STW snapshotting skips /proc/self/maps regardless of VMA count. No-op on other OSes.
GRUAGACH_API void register_current_thread_stack() noexcept;
GRUAGACH_API void unregister_current_thread_stack() noexcept;

}  // namespace gruagach
