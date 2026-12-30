#pragma once

#include "gruagach/allocator.hpp"
#include "gruagach/gc_log.hpp"
#include "gruagach/reflection.hpp"
#include "gruagach/thread_snapshot.hpp"
#include "gruagach/treiber_stack.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <type_traits>

namespace gruagach {

std::int64_t current_process_id() noexcept;

struct CollectorConfig {
    bool scan_globals = true;
    std::size_t auto_collect_threshold_bytes = 0;  // 0 = manual collection
    bool drain_on_exit = true;
    bool ordered_destruction = true;
    GcLogConfig log{};
};

struct CollectionStats {
    static constexpr std::size_t kAgeBuckets = kGcAgeBuckets;

    std::uint64_t cycle_id = 0;
    std::size_t live_objects = 0;
    std::size_t collected_objects = 0;
    std::size_t bytes_reclaimed = 0;
    std::size_t heap_before_bytes = 0;
    std::size_t heap_after_bytes = 0;
    std::size_t threads_snapshotted = 0;
    std::size_t adopted_objects = 0;
    std::uint64_t suspend_us = 0;
    std::uint64_t fork_us = 0;
    std::uint64_t stw_pause_us = 0;
    std::uint64_t trace_time_us = 0;
    std::uint64_t delete_time_us = 0;
    std::uint64_t total_time_us = 0;
    std::int64_t child_pid = -1;
    GenerationCounters eden{};
    GenerationCounters survivor{};
    GenerationCounters old_gen{};
    std::size_t promoted_objects = 0;
    std::size_t promoted_bytes = 0;
    std::array<std::size_t, kAgeBuckets> age_objects{};
    std::array<std::size_t, kAgeBuckets> age_bytes{};
};

class Collector {
public:
    static constexpr std::size_t kMaxGlobalRanges = 16;
    static constexpr std::size_t kMaxExplicitRoots = 1024;
    static constexpr std::size_t kNumIntakeShards = 16;

    static Collector& instance() noexcept;

    Collector(const Collector&) = delete;
    Collector& operator=(const Collector&) = delete;

    void configure(const CollectorConfig& config) noexcept;
    void set_log_level(GcLogLevel level) noexcept;
    void flush_logs() noexcept;
    std::uint64_t dropped_log_count() const noexcept;
    const CollectorConfig& config() const noexcept { return config_; }
    std::uint64_t cycle_count() const noexcept {
        return cycle_counter_.load(std::memory_order_acquire);
    }

    // Lock-free allocation on the managed mmap-backed heap.
    void* allocate(std::size_t size,
                   std::size_t alignment,
                   const TypeDescriptor* desc) noexcept;

    // Called from placement operator delete when a constructor throws.
    void abort_allocation(void* payload) noexcept;

    // Runs a synchronous fork-based collection and dispatches deletes on the
    // calling (main) process before returning.
    CollectionStats collect();

    // Captures a quick STW snapshot, forks a child tracer, immediately resumes
    // peer threads, and spawns a lightweight reaper thread to enqueue dead
    // objects onto the lock-free pending_deletes_ Treiber stack.
    // Call wait_for_collection() and process_deletes() on the main process.
    bool collect_async();

    // Joins the async reaper thread if an async collection is in flight.
    void wait_for_collection();

    // Must be called on the main process. Drains pending_deletes_, executes
    // object destructors, and returns memory to the slab allocator.
    std::size_t process_deletes() noexcept;

    // Drains pending_deletes_, all intake shards, and all remaining tracked
    // objects without forking. Executes ~T() for Active objects on the calling
    // thread (skipping Aborted allocations) and deallocates/unmaps all blocks.
    // Automatically invoked by ~Collector() when config_.drain_on_exit is true.
    std::size_t drain_all() noexcept;

    // Lock-free explicit root registration.
    bool add_root(void** slot) noexcept;
    void remove_root(void** slot) noexcept;

    std::size_t live_object_count() const noexcept {
        return allocator_.alloc_count();
    }

    std::size_t bytes_allocated() const noexcept {
        return allocator_.bytes_allocated();
    }

    std::size_t pending_delete_count() const noexcept {
        return pending_delete_count_.load(std::memory_order_acquire);
    }

    bool is_collecting() const noexcept {
        return collecting_.load(std::memory_order_acquire);
    }

    CollectionStats last_stats() const noexcept;

private:
    Collector() noexcept;
    ~Collector() noexcept;

    struct ForkCycle {
        std::int64_t pid = -1;
        int read_fd = -1;
        std::uint64_t cycle_id = 0;
        std::uint64_t start_us = 0;
        std::uint64_t suspend_us = 0;
        std::uint64_t fork_us = 0;
        std::uint64_t stw_pause_us = 0;
        std::size_t threads_snapshotted = 0;
        std::size_t adopted_objects = 0;
        std::uint16_t tenuring_threshold = 4;
        bool is_async = false;
        bool valid = false;
    };

    ForkCycle start_fork_cycle(bool is_async) noexcept;
    std::size_t splice_adopted_locked(AllocHeader* adopted) noexcept;
    void unlink_locked(AllocHeader* hdr) noexcept;
    CollectionStats finish_cycle_from_pipe(const ForkCycle& cycle) noexcept;
    std::size_t process_deletes_impl(bool emit_log, std::uint64_t* out_delete_us) noexcept;
    std::size_t drain_all_impl(bool is_exit) noexcept;
    void destroy_and_deallocate_batch(AllocHeader** headers, std::size_t count) noexcept;
    std::uint64_t uptime_us() const noexcept;

#if !defined(_WIN32)
    [[gnu::noinline]] void run_child_collector(int write_fd,
                                               AllocHeader* const* adopted_shards,
                                               std::size_t shard_count,
                                               std::uint64_t cycle_id,
                                               std::uint16_t tenuring_threshold) const noexcept;
#endif

    struct alignas(64) IntakeShard {
        TreiberStack<AllocHeader, &AllocHeader::intake_next> stack{};
    };

    CollectorConfig config_{};
    SlabAllocator allocator_{};

    // Sharded lock-free intake stacks eliminate single-head CAS contention across threads.
    std::array<IntakeShard, kNumIntakeShards> intake_shards_{};

    // Forked collector reaper pushes unreachable headers here for the main
    // process to destroy and reclaim.
    TreiberStack<AllocHeader, &AllocHeader::delete_next> pending_deletes_{};

    std::mutex track_mutex_{};
    AllocHeader* track_head_ = nullptr;

    std::array<std::atomic<void**>, kMaxExplicitRoots> explicit_roots_{};

    // Pre-populated before fork() so STW and child never invoke dyld.
    MemoryRange global_ranges_[kMaxGlobalRanges]{};
    std::size_t global_range_count_ = 0;

    // Pre-allocated snapshot buffers to avoid heap allocation during STW.
    SnapshotSession snapshot_session_{};

    alignas(64) std::atomic<std::size_t> pending_delete_count_{0};
    alignas(64) std::atomic<bool> collecting_{false};
    alignas(64) std::atomic<std::uint64_t> cycle_counter_{0};
    std::atomic<std::uint32_t> alloc_cycle_{0};
    std::uint64_t start_time_us_ = 0;

    AsyncGcLogger logger_{};
    std::mutex reaper_mutex_{};
    std::thread reaper_thread_{};

    mutable std::mutex stats_mutex_{};
    CollectionStats last_stats_{};
};

// RAII explicit root wrapper for storing a GC-managed pointer outside scanned
// stacks/globals or guaranteeing rooting across arbitrary lifetimes.
template <typename T>
class GcRoot {
public:
    explicit GcRoot(T* ptr = nullptr) noexcept : ptr_(ptr) {
        registered_ = Collector::instance().add_root(reinterpret_cast<void**>(&ptr_));
    }

    ~GcRoot() noexcept {
        if (registered_) {
            Collector::instance().remove_root(reinterpret_cast<void**>(&ptr_));
        }
    }

    GcRoot(const GcRoot&) = delete;
    GcRoot& operator=(const GcRoot&) = delete;
    GcRoot(GcRoot&&) = delete;
    GcRoot& operator=(GcRoot&&) = delete;

    GcRoot& operator=(T* ptr) noexcept {
        ptr_ = ptr;
        return *this;
    }

    [[nodiscard]] T* get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }

    template <typename U = T>
        requires (!std::is_void_v<U>)
    [[nodiscard]] U& operator*() const noexcept {
        return *ptr_;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }
    [[nodiscard]] operator T*() const noexcept { return ptr_; }

private:
    T* ptr_ = nullptr;
    bool registered_ = false;
};

}  // namespace gruagach
