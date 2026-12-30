#pragma once

#include "gruagach/allocator.hpp"
#include "gruagach/export.hpp"
#include "gruagach/gc_log.hpp"
#include "gruagach/memory_pressure.hpp"
#include "gruagach/reflection.hpp"
#include "gruagach/thread_snapshot.hpp"
#include "gruagach/treiber_stack.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace gruagach {

namespace detail {

struct alignas(16) RootSlot {
    std::atomic<void**> slot_ptr{nullptr};
    RootSlot* next_free = nullptr;
};

struct RootChunk {
    static constexpr std::size_t kSlots = 1024;
    RootChunk* next = nullptr;
    std::atomic<std::size_t> used{0};
    RootSlot slots[kSlots]{};
};

}  // namespace detail

GRUAGACH_API std::int64_t current_process_id() noexcept;

enum class AutoCollectMode : std::uint8_t {
    Disabled = 0,
    Async = 1,
    Sync = 2,
};

enum class AutoDeletePolicy : std::uint8_t {
    Explicit = 0,
    OnTrigger = 1,
    BoundedOnTrigger = 2,
};

struct CollectorConfig {
    bool scan_globals = true;
    std::size_t auto_collect_threshold_bytes = 0;  // Legacy shorthand: if > 0 and auto_mode == Disabled, enables Async with this min_heap_bytes
    bool drain_on_exit = true;
    bool ordered_destruction = true;
    bool enable_generational_minor_gc = false;
    std::uint32_t minor_cycles_per_major = 4;

    // Automatic GC triggering & pacing parameters.
    AutoCollectMode auto_mode = AutoCollectMode::Disabled;
    AutoDeletePolicy auto_delete_policy = AutoDeletePolicy::OnTrigger;
    std::size_t min_heap_bytes = 4 * 1024 * 1024;      // Floor for adaptive trigger target
    std::uint32_t heap_growth_percent = 100;           // Go GOGC style: live * (100 + pct) / 100
    std::size_t soft_memory_limit_bytes = 0;           // Go GOMEMLIMIT / JVM SoftMaxHeapSize (0 = off)
    std::uint32_t soft_limit_trigger_percent = 85;     // JVM IHOP % of soft_memory_limit_bytes
    std::size_t alloc_trigger_bytes = 0;               // Cumulative allocation budget since last GC (0 = off)
    std::uint32_t min_gc_interval_ms = 10;             // Anti-thrashing cooldown (bypassed by Critical/OOM)
    std::uint32_t max_gc_interval_ms = 0;              // Periodic background trigger when allocations occurred (0 = off)
    std::size_t max_deletes_per_trigger = 256;         // Batch cap when auto_delete_policy == BoundedOnTrigger
    bool oom_collect_retry = true;                     // Sync collect + retry once if vm_alloc returns nullptr

    // Cross-platform OS memory-pressure monitoring (macOS/Linux/cgroup/PSI/Windows).
    bool enable_os_memory_pressure = false;
    std::uint32_t memory_pressure_poll_ms = 250;
    std::uint32_t pressure_warning_avail_percent = 15;
    std::uint32_t pressure_critical_avail_percent = 5;
    std::uint32_t pressure_growth_divisor = 2;

    GcLogConfig log{};
};

struct CollectionStats {
    static constexpr std::size_t kAgeBuckets = kGcAgeBuckets;

    std::uint64_t cycle_id = 0;
    bool is_minor_gc = false;
    GcTriggerCause trigger_cause = GcTriggerCause::ManualSync;
    MemoryPressureLevel pressure_level = MemoryPressureLevel::Normal;
    std::size_t next_trigger_bytes = 0;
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

class GRUAGACH_API Collector {
public:
    static constexpr std::size_t kMaxGlobalRanges = 256;
    static constexpr std::size_t kMaxExplicitRoots = detail::RootChunk::kSlots;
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

    // Runs a synchronous generational Minor GC (scans only Young generation plus
    // dirty card-table Old->Young remembered-set entries). Falls back to Major
    // GC automatically if no Old generation has been promoted yet.
    CollectionStats collect_minor();

    // Captures a quick STW snapshot, forks a child tracer, immediately resumes
    // peer threads, and spawns a lightweight reaper thread to enqueue dead
    // objects onto the lock-free pending_deletes_ Treiber stack.
    // Call wait_for_collection() and process_deletes() on the main process.
    bool collect_async();

    // Asynchronous generational Minor GC variant of collect_async().
    bool collect_minor_async();

    // Joins the async reaper thread if an async collection is in flight.
    void wait_for_collection();

    // Must be called on the main process. Drains pending_deletes_, executes
    // object destructors, and returns memory to the slab allocator.
    std::size_t process_deletes() noexcept;

    // Like process_deletes(), but caps the number of destructors executed per call
    // (0 = unlimited). Useful for bounding foreground latency.
    std::size_t process_deletes_bounded(std::size_t max_count) noexcept;

    // Drains pending_deletes_, all intake shards, and all remaining tracked
    // objects without forking. Executes ~T() for Active objects on the calling
    // thread (skipping Aborted allocations) and deallocates/unmaps all blocks.
    // Automatically invoked by ~Collector() when config_.drain_on_exit is true.
    std::size_t drain_all() noexcept;

    // Queries OS (or container cgroup) memory pressure using configured thresholds.
    MemoryPressureSnapshot query_memory_pressure() const noexcept;

    // Overrides detected OS pressure level for deterministic testing/tuning.
    void simulate_memory_pressure(MemoryPressureLevel level, bool enabled = true) noexcept;

    std::size_t next_auto_trigger_bytes() const noexcept {
        return next_trigger_bytes_.load(std::memory_order_relaxed);
    }

    std::uint64_t auto_trigger_count() const noexcept {
        return auto_trigger_count_.load(std::memory_order_relaxed);
    }

    std::uint64_t total_bytes_allocated() const noexcept {
        return allocator_.total_bytes_allocated();
    }

    std::size_t dontfork_bytes() const noexcept {
        return allocator_.dontfork_bytes();
    }

    std::size_t slab_chunk_count() const noexcept {
        return allocator_.slab_chunk_count();
    }

    // O(1) lock-free growable explicit root registration.
    detail::RootSlot* register_root(void** slot) noexcept;
    void unregister_root(detail::RootSlot* handle) noexcept;
    bool add_root(void** slot) noexcept;
    void remove_root(void** slot) noexcept;

    // Shared-object / plugin global root registration (call unregister before dlclose/FreeLibrary).
    bool register_module_globals(const void* addr_in_module) noexcept;
    void unregister_module_globals(const void* addr_in_module) noexcept;
    std::size_t refresh_global_ranges() noexcept;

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
        GcTriggerCause cause = GcTriggerCause::ManualSync;
        bool is_async = false;
        bool is_minor = false;
        bool valid = false;
    };

    CollectionStats collect_with_cause(GcTriggerCause cause, bool is_minor = false);
    bool collect_async_with_cause(GcTriggerCause cause, bool is_minor = false);
    ForkCycle start_fork_cycle(bool is_async, GcTriggerCause cause, bool is_minor) noexcept;
    std::size_t splice_adopted_locked(AllocHeader* adopted) noexcept;
    void unlink_locked(AllocHeader* hdr) noexcept;
    void promote_young_to_old_locked(std::uint32_t new_cutoff) noexcept;
    void track_special_locked(AllocHeader* hdr) noexcept;
    void untrack_special_locked(AllocHeader* hdr) noexcept;
    void clear_special_locked() noexcept;
    CollectionStats finish_cycle_from_pipe(const ForkCycle& cycle) noexcept;
    std::size_t process_deletes_impl(bool emit_log,
                                     std::uint64_t* out_delete_us,
                                     std::size_t max_count = 0) noexcept;
    std::size_t drain_all_impl(bool is_exit) noexcept;
    void destroy_and_deallocate_batch(AllocHeader** headers,
                                      std::size_t count,
                                      bool preordered = false) noexcept;
    std::uint64_t uptime_us() const noexcept;

    // Automatic triggering & adaptive pacing helpers (slow path only).
    MemoryPressureLevel effective_pressure_level() const noexcept;
    std::size_t compute_next_trigger_bytes(std::size_t live_bytes,
                                           MemoryPressureLevel pressure) const noexcept;
    void update_pacing_after_cycle(std::size_t live_bytes,
                                   std::uint64_t cycle_end_us) noexcept;
    void refresh_pacing_target() noexcept;
    void maybe_auto_trigger(std::size_t block_size, std::uint8_t size_class) noexcept;
    void try_oom_recover() noexcept;
    void update_watcher_thread() noexcept;
    void stop_watcher_thread() noexcept;
    void watcher_loop() noexcept;

#if !defined(_WIN32)
    [[gnu::noinline]] void run_child_collector(int write_fd,
                                               AllocHeader* const* adopted_shards,
                                               std::size_t shard_count,
                                               const SlabChunk* chunks_head,
                                               std::uint64_t cycle_id,
                                               std::uint16_t tenuring_threshold,
                                               bool is_minor,
                                               std::uint32_t old_cutoff) const noexcept;
#else
    void win_track_special_locked(AllocHeader* hdr) noexcept;
    void win_untrack_special_locked(AllocHeader* hdr) noexcept;
    void win_clear_special_locked() noexcept;
    void* start_win_cycle(bool is_async,
                          GcTriggerCause cause,
                          bool is_minor,
                          std::uintptr_t self_sp_floor,
                          std::uint64_t start_us) noexcept;
    [[gnu::noinline]] CollectionStats run_win_concurrent_cycle(void* raw_state,
                                                               bool is_async,
                                                               std::uintptr_t self_sp_floor) noexcept;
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
    AllocHeader* young_track_head_ = nullptr;
    AllocHeader* young_track_tail_ = nullptr;
    AllocHeader* old_track_head_ = nullptr;
    std::uint32_t old_gen_cutoff_cycle_ = 0;
    std::uint32_t minor_cycles_since_major_ = 0;
    std::vector<AllocHeader*> large_objs_{};
    std::unordered_map<AllocHeader*, std::size_t> large_idx_{};
    std::vector<AllocHeader*> unbarriered_objs_{};
    std::unordered_map<AllocHeader*, std::size_t> unbarriered_idx_{};
#if defined(_WIN32)
    std::vector<AllocHeader*> win_dyn_objs_{};
    std::unordered_map<AllocHeader*, std::size_t> win_dyn_idx_{};
    std::vector<AllocHeader*> win_large_ww_objs_{};
    std::unordered_map<AllocHeader*, std::size_t> win_large_ww_idx_{};
    std::size_t win_non_ww_large_count_ = 0;
    bool win_tracking_degraded_ = false;
    std::size_t win_prev_roots_cap_ = 2048;
    std::size_t win_prev_dyn_edges_cap_ = 256;
#endif

    detail::RootChunk inline_root_chunk_{};
    std::atomic<detail::RootChunk*> root_chunks_head_{nullptr};
    std::atomic<detail::RootChunk*> active_root_chunk_{nullptr};
    TreiberStack<detail::RootSlot, &detail::RootSlot::next_free> free_root_slots_{};
    std::mutex root_grow_mutex_{};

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

    // Lock-free cached trigger & pacing state read on the allocator slow path.
    alignas(64) std::atomic<bool> auto_trigger_active_{false};
    std::atomic<bool> oom_collect_retry_{true};
    std::atomic<std::uint8_t> effective_auto_mode_{0};
    std::atomic<std::uint8_t> auto_delete_policy_{static_cast<std::uint8_t>(AutoDeletePolicy::OnTrigger)};
    std::atomic<std::size_t> max_deletes_per_trigger_{256};
    std::atomic<std::size_t> effective_min_heap_bytes_{4 * 1024 * 1024};
    std::atomic<std::uint32_t> heap_growth_percent_{100};
    std::atomic<std::size_t> soft_trigger_bytes_{0};
    std::atomic<std::size_t> alloc_trigger_bytes_{0};
    std::atomic<std::uint64_t> min_gc_interval_us_{10'000};
    std::atomic<std::uint64_t> max_gc_interval_us_{0};
    std::atomic<std::uint32_t> pressure_growth_divisor_{2};
    std::atomic<std::size_t> next_trigger_bytes_{4 * 1024 * 1024};
    std::atomic<std::size_t> last_live_bytes_{0};
    std::atomic<std::uint64_t> last_gc_end_us_{0};
    std::atomic<std::uint64_t> last_gc_total_alloc_bytes_{0};
    std::atomic<std::uint64_t> auto_trigger_count_{0};

    // Cached OS / simulated memory pressure state.
    std::atomic<std::uint8_t> os_pressure_level_{static_cast<std::uint8_t>(MemoryPressureLevel::Normal)};
    std::atomic<bool> sim_pressure_enabled_{false};
    std::atomic<std::uint8_t> sim_pressure_level_{static_cast<std::uint8_t>(MemoryPressureLevel::Normal)};
    std::atomic<std::uint64_t> cached_rss_bytes_{0};
    std::atomic<std::uint32_t> memory_pressure_poll_ms_{250};
    std::atomic<bool> enable_os_memory_pressure_{false};
    std::atomic<bool> enable_generational_minor_gc_{false};
    std::atomic<std::uint32_t> minor_cycles_per_major_{4};
    std::atomic<std::uint32_t> pressure_warning_avail_percent_{15};
    std::atomic<std::uint32_t> pressure_critical_avail_percent_{5};

    AsyncGcLogger logger_{};
    std::mutex reaper_mutex_{};
    std::thread reaper_thread_{};

    std::mutex watcher_lifecycle_mutex_{};
    std::mutex watcher_mutex_{};
    std::condition_variable watcher_cv_{};
    bool watcher_stop_ = false;
    bool watcher_running_ = false;
    std::thread watcher_thread_{};

    mutable std::mutex stats_mutex_{};
    CollectionStats last_stats_{};
};

// RAII explicit root wrapper for storing a GC-managed pointer outside scanned
// stacks/globals or guaranteeing rooting across arbitrary lifetimes.
template <typename T>
class GcRoot {
public:
    explicit GcRoot(T* ptr = nullptr) noexcept : ptr_(ptr) {
        handle_ = Collector::instance().register_root(reinterpret_cast<void**>(&ptr_));
    }

    ~GcRoot() noexcept {
        if (handle_ != nullptr) {
            Collector::instance().unregister_root(handle_);
        }
    }

    GcRoot(const GcRoot&) = delete;
    GcRoot& operator=(const GcRoot&) = delete;

    GcRoot(GcRoot&& other) noexcept : ptr_(other.ptr_), handle_(other.handle_) {
        if (handle_ != nullptr) {
            handle_->slot_ptr.store(reinterpret_cast<void**>(&ptr_), std::memory_order_release);
        }
        other.handle_ = nullptr;
        other.ptr_ = nullptr;
    }

    GcRoot& operator=(GcRoot&& other) noexcept {
        if (this != &other) {
            if (handle_ != nullptr) {
                Collector::instance().unregister_root(handle_);
            }
            ptr_ = other.ptr_;
            handle_ = other.handle_;
            if (handle_ != nullptr) {
                handle_->slot_ptr.store(reinterpret_cast<void**>(&ptr_), std::memory_order_release);
            }
            other.handle_ = nullptr;
            other.ptr_ = nullptr;
        }
        return *this;
    }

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
    detail::RootSlot* handle_ = nullptr;
};

}  // namespace gruagach
