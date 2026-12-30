#include "gruagach/collector.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#define GRUAGACH_NO_ASAN [[gnu::no_sanitize_address]]
#else
#define GRUAGACH_NO_ASAN
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <signal.h>
#include <sys/syscall.h>
#endif

#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif

#if defined(GRUAGACH_COVERAGE)
extern "C" {
void __gcov_reset(void);
void __gcov_dump(void);
}
#endif
#endif

namespace gruagach {

std::int64_t current_process_id() noexcept {
#if defined(_WIN32)
    return static_cast<std::int64_t>(GetCurrentProcessId());
#else
    return static_cast<std::int64_t>(getpid());
#endif
}

namespace {

std::uint64_t now_us() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

bool is_active_header(const AllocHeader* hdr) noexcept {
    return hdr != nullptr &&
           hdr->magic == AllocHeader::kMagic &&
           hdr->payload != nullptr &&
           hdr->state.load(std::memory_order_relaxed) ==
               static_cast<std::uint8_t>(AllocState::Active);
}

std::size_t align_up_8(std::size_t n) noexcept {
    return (n + 7) & ~std::size_t{7};
}

inline constexpr std::size_t kNotFound = ~std::size_t{0};

struct GenStatsAccum {
    GenerationCounters eden{};
    GenerationCounters survivor{};
    GenerationCounters old_gen{};
    std::size_t promoted_objects = 0;
    std::size_t promoted_bytes = 0;
    std::array<std::size_t, kGcAgeBuckets> age_objects{};
    std::array<std::size_t, kGcAgeBuckets> age_bytes{};
};

void accumulate_gen_stats(GenStatsAccum& acc,
                          std::uint32_t birth_cycle,
                          std::size_t block_size,
                          std::uint64_t cycle_id,
                          std::uint16_t tenuring_threshold,
                          bool survived) noexcept {
    const std::uint32_t cur = static_cast<std::uint32_t>(cycle_id);
    const std::uint32_t age = (cur >= birth_cycle) ? (cur - birth_cycle) : 0u;
    const std::uint32_t eff_threshold =
        tenuring_threshold > 0 ? static_cast<std::uint32_t>(tenuring_threshold) : 1u;

    if (age == 0) {
        acc.eden.before_objects += 1;
        acc.eden.before_bytes += block_size;
        if (survived) {
            acc.eden.after_objects += 1;
            acc.eden.after_bytes += block_size;
        }
    } else if (age < eff_threshold) {
        acc.survivor.before_objects += 1;
        acc.survivor.before_bytes += block_size;
        if (survived) {
            acc.survivor.after_objects += 1;
            acc.survivor.after_bytes += block_size;
        }
    } else if (age == eff_threshold) {
        acc.survivor.before_objects += 1;
        acc.survivor.before_bytes += block_size;
        if (survived) {
            acc.old_gen.after_objects += 1;
            acc.old_gen.after_bytes += block_size;
            acc.promoted_objects += 1;
            acc.promoted_bytes += block_size;
        }
    } else {
        acc.old_gen.before_objects += 1;
        acc.old_gen.before_bytes += block_size;
        if (survived) {
            acc.old_gen.after_objects += 1;
            acc.old_gen.after_bytes += block_size;
        }
    }

    if (survived) {
        const std::size_t bucket =
            age < kGcAgeBuckets ? static_cast<std::size_t>(age) : (kGcAgeBuckets - 1);
        acc.age_objects[bucket] += 1;
        acc.age_bytes[bucket] += block_size;
    }
}

void apply_gen_stats(CollectionStats& stats, const GenStatsAccum& acc) noexcept {
    stats.eden = acc.eden;
    stats.survivor = acc.survivor;
    stats.old_gen = acc.old_gen;
    stats.promoted_objects = acc.promoted_objects;
    stats.promoted_bytes = acc.promoted_bytes;
    stats.age_objects = acc.age_objects;
    stats.age_bytes = acc.age_bytes;
    stats.heap_before_bytes =
        acc.eden.before_bytes + acc.survivor.before_bytes + acc.old_gen.before_bytes;
    stats.heap_after_bytes =
        acc.eden.after_bytes + acc.survivor.after_bytes + acc.old_gen.after_bytes;
}

#if !defined(_WIN32)
struct ChildTraceSummary {
    static constexpr std::uint64_t kMagic = 0x4743545241434531ULL;  // "GCTRACE1"

    std::uint64_t magic = kMagic;
    std::uint64_t trace_time_us = 0;
    GenStatsAccum gen{};
};

bool read_exact(int fd, void* buf, std::size_t bytes) noexcept {
    auto* ptr = static_cast<std::byte*>(buf);
    std::size_t got = 0;
    while (got < bytes) {
        const ssize_t rc = read(fd, ptr + got, bytes - got);
        if (rc > 0) {
            got += static_cast<std::size_t>(rc);
        } else if (rc < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}
[[noreturn]] void child_exit(int code) noexcept {
#if defined(GRUAGACH_COVERAGE)
    __gcov_dump();
#endif
    _exit(code);
}

#if defined(__APPLE__)
extern "C" pid_t __fork(void);
#endif

pid_t fork_snapshot_process() noexcept {
#if defined(__linux__)
    // Use raw SYS_clone to bypass glibc pthread_atfork / malloc locks held by
    // signal-parked peer threads.
    return static_cast<pid_t>(syscall(SYS_clone, SIGCHLD, 0, nullptr, nullptr, 0));
#elif defined(__APPLE__)
    // Call libsystem_kernel's __fork() directly to bypass libSystem_atfork_prepare /
    // _malloc_fork_prepare, which would otherwise deadlock on _os_unfair_lock if a
    // Mach-suspended peer thread is inside malloc(). The child is strictly malloc-free.
    return __fork();
#else
    return fork();
#endif
}

bool write_all(int fd, const void* buf, std::size_t bytes) noexcept {
    const auto* ptr = static_cast<const std::byte*>(buf);
    std::size_t written = 0;
    while (written < bytes) {
        const ssize_t rc = write(fd, ptr + written, bytes - written);
        if (rc > 0) {
            written += static_cast<std::size_t>(rc);
        } else if (rc < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

ssize_t read_some(int fd, void* buf, std::size_t bytes) noexcept {
    for (;;) {
        const ssize_t rc = read(fd, buf, bytes);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        return rc;
    }
}

// ---------- Child-only async-signal-safe, malloc-free tracer helpers ----------

struct TraceEntry {
    std::uintptr_t start;
    std::uintptr_t end;
    AllocHeader* hdr;
};

void sift_down(TraceEntry* arr, std::size_t start, std::size_t end) noexcept {
    std::size_t root = start;
    for (;;) {
        const std::size_t child = 2 * root + 1;
        if (child >= end) {
            return;
        }
        std::size_t swap_idx = root;
        if (arr[swap_idx].start < arr[child].start) {
            swap_idx = child;
        }
        if (child + 1 < end && arr[swap_idx].start < arr[child + 1].start) {
            swap_idx = child + 1;
        }
        if (swap_idx == root) {
            return;
        }
        const TraceEntry tmp = arr[root];
        arr[root] = arr[swap_idx];
        arr[swap_idx] = tmp;
        root = swap_idx;
    }
}

// Iterative in-place heapsort (zero heap allocation, zero recursion).
void heapsort_entries(TraceEntry* arr, std::size_t n) noexcept {
    if (n < 2) {
        return;
    }
    for (std::size_t i = n / 2; i > 0; --i) {
        sift_down(arr, i - 1, n);
    }
    for (std::size_t end = n; end > 1; --end) {
        const TraceEntry tmp = arr[0];
        arr[0] = arr[end - 1];
        arr[end - 1] = tmp;
        sift_down(arr, 0, end - 1);
    }
}

std::size_t find_entry(const TraceEntry* arr, std::size_t n, std::uintptr_t addr) noexcept {
    std::size_t lo = 0;
    std::size_t hi = n;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (addr < arr[mid].start) {
            hi = mid;
        } else if (addr >= arr[mid].end) {
            lo = mid + 1;
        } else {
            return mid;
        }
    }
    return kNotFound;
}

struct TraceContext {
    TraceEntry* entries = nullptr;
    std::size_t count = 0;
    std::uint8_t* marked = nullptr;
    std::uint32_t* worklist = nullptr;
    std::size_t work_tail = 0;
    std::uintptr_t min_addr = 0;
    std::uintptr_t max_addr = 0;
};

void mark_address(TraceContext& ctx, std::uintptr_t addr) noexcept {
    if (addr < ctx.min_addr || addr >= ctx.max_addr) {
        return;
    }
    const std::size_t idx = find_entry(ctx.entries, ctx.count, addr);
    if (idx != kNotFound && ctx.marked[idx] == 0) {
        ctx.marked[idx] = 1;
        ctx.worklist[ctx.work_tail++] = static_cast<std::uint32_t>(idx);
    }
}

void emit_ptr_callback(const void* ptr, void* raw_ctx) noexcept {
    auto* ctx = static_cast<TraceContext*>(raw_ctx);
    mark_address(*ctx, reinterpret_cast<std::uintptr_t>(ptr));
}

GRUAGACH_NO_ASAN void scan_range_conservative(TraceContext& ctx,
                                              std::uintptr_t start,
                                              std::uintptr_t end,
                                              std::uintptr_t skip_lo,
                                              std::uintptr_t skip_hi) noexcept {
    if (end <= start) {
        return;
    }
    const std::uintptr_t aligned_start = (start + sizeof(std::uintptr_t) - 1) &
                                         ~(sizeof(std::uintptr_t) - 1);
    const std::uintptr_t aligned_end = end & ~(sizeof(std::uintptr_t) - 1);
    for (std::uintptr_t addr = aligned_start; addr + sizeof(std::uintptr_t) <= aligned_end;
         addr += sizeof(std::uintptr_t)) {
        if (addr >= skip_lo && addr < skip_hi) {
            continue;
        }
        std::uintptr_t word = 0;
#if defined(__SANITIZE_ADDRESS__)
        word = *reinterpret_cast<const std::uintptr_t*>(addr);
#else
        std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
#endif
        mark_address(ctx, word);
    }
}

#endif  // !defined(_WIN32)

#if defined(_WIN32)

// Win32 VirtualAlloc-backed growable buffer so STW snapshotting never touches
// the C/Win32 heap while peer threads are suspended.
template <typename T>
struct VmVec {
    T* data = nullptr;
    std::size_t size = 0;
    std::size_t cap = 0;

    bool reserve(std::size_t need) noexcept {
        if (need <= cap) {
            return true;
        }
        std::size_t new_cap = cap > 0 ? cap : 1024;
        while (new_cap < need) {
            new_cap *= 2;
        }
        const std::size_t bytes = new_cap * sizeof(T);
        void* mem = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (mem == nullptr) {
            return false;
        }
        if (data != nullptr && size > 0) {
            std::memcpy(mem, data, size * sizeof(T));
            VirtualFree(data, 0, MEM_RELEASE);
        } else if (data != nullptr) {
            VirtualFree(data, 0, MEM_RELEASE);
        }
        data = static_cast<T*>(mem);
        cap = new_cap;
        return true;
    }

    bool push(const T& val) noexcept {
        if (size >= cap && !reserve(size + 1)) {
            return false;
        }
        data[size++] = val;
        return true;
    }

    void free_all() noexcept {
        if (data != nullptr) {
            VirtualFree(data, 0, MEM_RELEASE);
            data = nullptr;
        }
        size = 0;
        cap = 0;
    }
};

struct WinTraceEntry {
    std::uintptr_t start;
    std::uintptr_t end;
    AllocHeader* hdr;
    std::size_t edge_begin;
    std::size_t edge_count;
};

struct WinSnapshot {
    VmVec<WinTraceEntry> entries{};
    VmVec<std::uintptr_t> roots{};
    VmVec<std::uintptr_t> edges{};
    std::uintptr_t min_addr = 0;
    std::uintptr_t max_addr = 0;
    std::uint64_t start_us = 0;
    std::uint64_t stw_pause_us = 0;

    void release() noexcept {
        entries.free_all();
        roots.free_all();
        edges.free_all();
        VirtualFree(this, 0, MEM_RELEASE);
    }
};

struct WinEmitCtx {
    VmVec<std::uintptr_t>* out;
    std::uintptr_t min_addr;
    std::uintptr_t max_addr;
    bool ok;
};

void win_emit_ptr(const void* ptr, void* raw_ctx) noexcept {
    if (ptr == nullptr) {
        return;
    }
    auto* ctx = static_cast<WinEmitCtx*>(raw_ctx);
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (addr >= ctx->min_addr && addr < ctx->max_addr) {
        if (!ctx->out->push(addr)) {
            ctx->ok = false;
        }
    }
}

void win_scan_range(WinEmitCtx& ctx, std::uintptr_t start, std::uintptr_t end) noexcept {
    const std::uintptr_t aligned_start = align_up_8(start);
    for (std::uintptr_t addr = aligned_start; addr + sizeof(std::uintptr_t) <= end;
         addr += sizeof(std::uintptr_t)) {
        std::uintptr_t word = 0;
        std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
        if (word >= ctx.min_addr && word < ctx.max_addr) {
            if (!ctx.out->push(word)) {
                ctx.ok = false;
                return;
            }
        }
    }
}

void win_sift_down(WinTraceEntry* arr, std::size_t start, std::size_t end) noexcept {
    std::size_t root = start;
    for (;;) {
        const std::size_t child = 2 * root + 1;
        if (child >= end) {
            return;
        }
        std::size_t swap_idx = root;
        if (arr[swap_idx].start < arr[child].start) {
            swap_idx = child;
        }
        if (child + 1 < end && arr[swap_idx].start < arr[child + 1].start) {
            swap_idx = child + 1;
        }
        if (swap_idx == root) {
            return;
        }
        const WinTraceEntry tmp = arr[root];
        arr[root] = arr[swap_idx];
        arr[swap_idx] = tmp;
        root = swap_idx;
    }
}

void win_heapsort(WinTraceEntry* arr, std::size_t n) noexcept {
    if (n < 2) {
        return;
    }
    for (std::size_t i = n / 2; i > 0; --i) {
        win_sift_down(arr, i - 1, n);
    }
    for (std::size_t end = n; end > 1; --end) {
        const WinTraceEntry tmp = arr[0];
        arr[0] = arr[end - 1];
        arr[end - 1] = tmp;
        win_sift_down(arr, 0, end - 1);
    }
}

std::size_t win_find_entry(const WinTraceEntry* arr, std::size_t n, std::uintptr_t addr) noexcept {
    std::size_t lo = 0;
    std::size_t hi = n;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (addr < arr[mid].start) {
            hi = mid;
        } else if (addr >= arr[mid].end) {
            lo = mid + 1;
        } else {
            return mid;
        }
    }
    return kNotFound;
}

#endif

}  // namespace

Collector& Collector::instance() noexcept {
    static Collector s_instance;
    return s_instance;
}

Collector::Collector() noexcept : start_time_us_(now_us()) {
    for (auto& slot : explicit_roots_) {
        slot.store(nullptr, std::memory_order_relaxed);
    }
    last_gc_end_us_.store(start_time_us_, std::memory_order_relaxed);
    refresh_pacing_target();
    if (const char* env_log = std::getenv("GRUAGACH_GC_LOG"); env_log != nullptr) {
        const GcLogLevel parsed = parse_gc_log_level_env(env_log);
        if (parsed != GcLogLevel::Off) {
            config_.log.level = parsed;
            logger_.configure(config_.log);
        }
    }
    global_range_count_ = discover_global_ranges(global_ranges_, kMaxGlobalRanges);
}

Collector::~Collector() noexcept {
    stop_watcher_thread();
    if (config_.drain_on_exit) {
        (void)drain_all_impl(true);
    } else {
        wait_for_collection();
        (void)process_deletes_impl(false, nullptr);
    }
    // Flush queued exit-drain events and join the background logger thread
    // before SlabAllocator::~SlabAllocator() runs.
    logger_.shutdown();
}

void Collector::configure(const CollectorConfig& config) noexcept {
    const std::uint64_t prev_max_interval = max_gc_interval_us_.load(std::memory_order_relaxed);
    config_ = config;
    logger_.configure(config_.log);

    AutoCollectMode eff_mode = config_.auto_mode;
    std::size_t eff_min_heap = config_.min_heap_bytes;
    if (eff_mode == AutoCollectMode::Disabled && config_.auto_collect_threshold_bytes > 0) {
        eff_mode = AutoCollectMode::Async;
        eff_min_heap = config_.auto_collect_threshold_bytes;
    }

    std::size_t soft_trigger = 0;
    if (config_.soft_memory_limit_bytes > 0) {
        const std::uint32_t pct =
            config_.soft_limit_trigger_percent == 0 ? 1u :
            (config_.soft_limit_trigger_percent > 100u ? 100u : config_.soft_limit_trigger_percent);
        const std::size_t lim = config_.soft_memory_limit_bytes;
        soft_trigger = (lim / 100u) * pct + ((lim % 100u) * pct) / 100u;
        if (soft_trigger == 0) {
            soft_trigger = 1;
        }
    }

    const std::uint64_t new_max_interval =
        static_cast<std::uint64_t>(config_.max_gc_interval_ms) * 1000ULL;

    oom_collect_retry_.store(config_.oom_collect_retry, std::memory_order_relaxed);
    effective_auto_mode_.store(static_cast<std::uint8_t>(eff_mode), std::memory_order_relaxed);
    auto_delete_policy_.store(static_cast<std::uint8_t>(config_.auto_delete_policy),
                              std::memory_order_relaxed);
    max_deletes_per_trigger_.store(config_.max_deletes_per_trigger, std::memory_order_relaxed);
    effective_min_heap_bytes_.store(eff_min_heap, std::memory_order_relaxed);
    heap_growth_percent_.store(config_.heap_growth_percent, std::memory_order_relaxed);
    soft_trigger_bytes_.store(soft_trigger, std::memory_order_relaxed);
    alloc_trigger_bytes_.store(config_.alloc_trigger_bytes, std::memory_order_relaxed);
    min_gc_interval_us_.store(static_cast<std::uint64_t>(config_.min_gc_interval_ms) * 1000ULL,
                              std::memory_order_relaxed);
    max_gc_interval_us_.store(new_max_interval, std::memory_order_relaxed);
    pressure_growth_divisor_.store(config_.pressure_growth_divisor > 0 ? config_.pressure_growth_divisor : 1u,
                                   std::memory_order_relaxed);
    enable_os_memory_pressure_.store(config_.enable_os_memory_pressure, std::memory_order_relaxed);
    memory_pressure_poll_ms_.store(config_.memory_pressure_poll_ms > 0 ? config_.memory_pressure_poll_ms : 1u,
                                   std::memory_order_relaxed);
    pressure_warning_avail_percent_.store(config_.pressure_warning_avail_percent,
                                          std::memory_order_relaxed);
    pressure_critical_avail_percent_.store(config_.pressure_critical_avail_percent,
                                           std::memory_order_relaxed);

    if (prev_max_interval == 0 && new_max_interval > 0) {
        last_gc_end_us_.store(now_us(), std::memory_order_relaxed);
        last_gc_total_alloc_bytes_.store(allocator_.total_bytes_allocated(),
                                         std::memory_order_relaxed);
    }

    refresh_pacing_target();
    auto_trigger_active_.store(eff_mode != AutoCollectMode::Disabled, std::memory_order_release);
    update_watcher_thread();
}

void Collector::set_log_level(GcLogLevel level) noexcept {
    config_.log.level = level;
    logger_.set_level(level);
}

void Collector::flush_logs() noexcept {
    logger_.flush();
}

std::uint64_t Collector::dropped_log_count() const noexcept {
    return logger_.dropped_count();
}

std::uint64_t Collector::uptime_us() const noexcept {
    const std::uint64_t now = now_us();
    return now >= start_time_us_ ? (now - start_time_us_) : 0;
}

MemoryPressureLevel Collector::effective_pressure_level() const noexcept {
    if (sim_pressure_enabled_.load(std::memory_order_relaxed)) {
        return static_cast<MemoryPressureLevel>(
            sim_pressure_level_.load(std::memory_order_relaxed));
    }
    return static_cast<MemoryPressureLevel>(
        os_pressure_level_.load(std::memory_order_relaxed));
}

MemoryPressureSnapshot Collector::query_memory_pressure() const noexcept {
    MemoryPressureThresholds t{};
    t.warning_avail_percent = pressure_warning_avail_percent_.load(std::memory_order_relaxed);
    t.critical_avail_percent = pressure_critical_avail_percent_.load(std::memory_order_relaxed);
    MemoryPressureSnapshot snap = query_os_memory_pressure(t);
    if (sim_pressure_enabled_.load(std::memory_order_relaxed)) {
        snap.level = static_cast<MemoryPressureLevel>(
            sim_pressure_level_.load(std::memory_order_relaxed));
    }
    return snap;
}

void Collector::simulate_memory_pressure(MemoryPressureLevel level, bool enabled) noexcept {
    sim_pressure_level_.store(static_cast<std::uint8_t>(level), std::memory_order_relaxed);
    sim_pressure_enabled_.store(enabled, std::memory_order_release);
    refresh_pacing_target();
    {
        std::lock_guard<std::mutex> lock(watcher_mutex_);
    }
    watcher_cv_.notify_all();
}

std::size_t Collector::compute_next_trigger_bytes(std::size_t live_bytes,
                                                  MemoryPressureLevel pressure) const noexcept {
    const std::size_t min_heap = effective_min_heap_bytes_.load(std::memory_order_relaxed);
    const std::size_t soft_trig = soft_trigger_bytes_.load(std::memory_order_relaxed);
    const std::uint32_t base_growth = heap_growth_percent_.load(std::memory_order_relaxed);
    const std::uint32_t divisor = pressure_growth_divisor_.load(std::memory_order_relaxed);

    std::uint32_t eff_growth = base_growth;
    std::size_t eff_min = min_heap;
    if (pressure == MemoryPressureLevel::Warning) {
        eff_growth = base_growth > 0 ? std::max<std::uint32_t>(1u, base_growth / std::max<std::uint32_t>(1u, divisor)) : 0u;
    } else if (pressure == MemoryPressureLevel::Critical) {
        eff_growth = 0u;
        eff_min = 0u;
    }

    // Overflow-safe: target = live_bytes * (100 + eff_growth) / 100
    std::size_t growth_add = 0;
    const std::size_t max_sz = ~std::size_t{0};
    if (eff_growth > 0 && live_bytes > 0) {
        const std::size_t q = live_bytes / 100u;
        const std::size_t r = live_bytes % 100u;
        if (q > max_sz / eff_growth) {
            growth_add = max_sz - live_bytes;
        } else {
            const std::size_t part1 = q * eff_growth;
            const std::size_t part2 = (r * eff_growth) / 100u;
            growth_add = (part1 > max_sz - part2) ? (max_sz - live_bytes) : (part1 + part2);
        }
    }
    std::size_t target = (live_bytes > max_sz - growth_add) ? max_sz : (live_bytes + growth_add);

    if (target < eff_min) {
        target = eff_min;
    }
    if (soft_trig > 0 && (target == 0 || target > soft_trig)) {
        target = soft_trig;
    }
    return target;
}

void Collector::refresh_pacing_target() noexcept {
    const std::size_t live = last_live_bytes_.load(std::memory_order_relaxed);
    const MemoryPressureLevel pressure = effective_pressure_level();
    const std::size_t next = compute_next_trigger_bytes(live, pressure);
    next_trigger_bytes_.store(next, std::memory_order_relaxed);
}

void Collector::update_pacing_after_cycle(std::size_t live_bytes,
                                          std::uint64_t cycle_end_us) noexcept {
    last_live_bytes_.store(live_bytes, std::memory_order_relaxed);
    last_gc_end_us_.store(cycle_end_us, std::memory_order_relaxed);
    last_gc_total_alloc_bytes_.store(allocator_.total_bytes_allocated(),
                                     std::memory_order_relaxed);
    const std::size_t next = compute_next_trigger_bytes(live_bytes, effective_pressure_level());
    next_trigger_bytes_.store(next, std::memory_order_relaxed);
}

[[gnu::noinline]] void Collector::try_oom_recover() noexcept {
    thread_local bool t_in_oom_recover = false;
    if (t_in_oom_recover) {
        return;
    }
    t_in_oom_recover = true;
    allocator_.flush_thread_cache();
    (void)collect_with_cause(GcTriggerCause::OomFallback);
    auto_trigger_count_.fetch_add(1, std::memory_order_relaxed);
    t_in_oom_recover = false;
}

[[gnu::noinline]] void Collector::maybe_auto_trigger(std::size_t block_size,
                                                     std::uint8_t size_class) noexcept {
    thread_local bool t_in_auto_trigger = false;
    if (t_in_auto_trigger) {
        return;
    }
    t_in_auto_trigger = true;

    struct Guard {
        bool& flag;
        ~Guard() noexcept { flag = false; }
    } guard{t_in_auto_trigger};

    // Keep allocator stats visible to `allocate()` slow-path checks cleanly.
    // OnTrigger opportunistic delete dispatch runs bounded batches to avoid latency spikes.
    if (next_trigger_bytes_.load(std::memory_order_relaxed) == 0 &&
        effective_auto_mode_.load(std::memory_order_relaxed) !=
            static_cast<std::uint8_t>(AutoCollectMode::Disabled)) {
        refresh_pacing_target();
    }
    const auto del_policy = static_cast<AutoDeletePolicy>(
        auto_delete_policy_.load(std::memory_order_relaxed));
    if (del_policy != AutoDeletePolicy::Explicit &&
        pending_delete_count_.load(std::memory_order_acquire) > 0) {
        const std::size_t cap =
            (del_policy == AutoDeletePolicy::BoundedOnTrigger)
                ? max_deletes_per_trigger_.load(std::memory_order_relaxed)
                : 0u;
        (void)process_deletes_impl(true, nullptr, cap);
    }

    const auto mode = static_cast<AutoCollectMode>(
        effective_auto_mode_.load(std::memory_order_relaxed));
    if (mode == AutoCollectMode::Disabled) {
        return;
    }

    thread_local std::size_t t_slow_accum_bytes = 0;
    const std::size_t batch_bytes =
        (size_class < SlabAllocator::kNumSizeClasses)
            ? (SlabAllocator::kTlabBatchSizes[size_class] * block_size)
            : block_size;
    t_slow_accum_bytes += batch_bytes;

    const MemoryPressureLevel pressure = effective_pressure_level();
    const std::size_t next_trig = next_trigger_bytes_.load(std::memory_order_relaxed);
    const std::size_t alloc_trig = alloc_trigger_bytes_.load(std::memory_order_relaxed);
    const std::size_t soft_trig = soft_trigger_bytes_.load(std::memory_order_relaxed);

    std::size_t smallest_target = next_trig;
    if (alloc_trig > 0 && (smallest_target == 0 || alloc_trig < smallest_target)) {
        smallest_target = alloc_trig;
    }
    std::size_t check_quantum = smallest_target / 4u;
    if (check_quantum < 16384u) {
        check_quantum = 16384u;
    } else if (check_quantum > 262144u) {
        check_quantum = 262144u;
    }

    const bool force_check =
        (pressure != MemoryPressureLevel::Normal) ||
        (size_class >= SlabAllocator::kNumSizeClasses) ||
        (t_slow_accum_bytes >= check_quantum);
    if (!force_check) {
        return;
    }
    t_slow_accum_bytes = 0;

    if (collecting_.load(std::memory_order_relaxed)) {
        return;
    }

    const std::size_t cur_bytes = allocator_.bytes_allocated();
    if (cur_bytes == 0) {
        return;
    }
    const std::uint64_t cur_total = allocator_.total_bytes_allocated();
    const std::uint64_t last_total = last_gc_total_alloc_bytes_.load(std::memory_order_relaxed);
    const std::uint64_t alloc_delta = cur_total >= last_total ? (cur_total - last_total) : 0ULL;
    const std::uint64_t cached_rss = cached_rss_bytes_.load(std::memory_order_relaxed);

    const std::uint64_t now = now_us();
    const std::uint64_t last_end = last_gc_end_us_.load(std::memory_order_relaxed);
    const std::uint64_t elapsed_us = now >= last_end ? (now - last_end) : 0ULL;
    const std::uint64_t cooldown_us = min_gc_interval_us_.load(std::memory_order_relaxed);

    bool should_trigger = false;
    GcTriggerCause cause = GcTriggerCause::HeapThreshold;

    if (pressure == MemoryPressureLevel::Critical) {
        // Bypass configured cooldown under Critical pressure (2 ms anti-spin floor).
        if (elapsed_us >= 2000ULL) {
            should_trigger = true;
            cause = GcTriggerCause::OsMemoryPressure;
        }
    } else if (soft_trig > 0 && (cur_bytes >= soft_trig || cached_rss >= soft_trig)) {
        // Soft memory limit overrides normal cooldown (1 ms anti-spin floor).
        if (elapsed_us >= cooldown_us || elapsed_us >= 1000ULL) {
            should_trigger = true;
            cause = GcTriggerCause::SoftMemoryLimit;
        }
    } else if (next_trig > 0 && cur_bytes >= (next_trig <= (~std::size_t{0} / 2u) ? next_trig * 2u : ~std::size_t{0})) {
        // Runaway allocation burst (>= 2x target) overrides normal cooldown (1 ms floor).
        if (elapsed_us >= cooldown_us || elapsed_us >= 1000ULL) {
            should_trigger = true;
            cause = GcTriggerCause::HeapThreshold;
        }
    } else if (elapsed_us >= cooldown_us) {
        if (pressure == MemoryPressureLevel::Warning) {
            should_trigger = true;
            cause = GcTriggerCause::OsMemoryPressure;
        } else if (alloc_trig > 0 && alloc_delta >= alloc_trig) {
            should_trigger = true;
            cause = GcTriggerCause::AllocRate;
        } else if (next_trig > 0 && cur_bytes >= next_trig) {
            should_trigger = true;
            cause = GcTriggerCause::HeapThreshold;
        }
    }

    if (!should_trigger) {
        return;
    }

    if (mode == AutoCollectMode::Async) {
        if (collect_async_with_cause(cause)) {
            auto_trigger_count_.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        auto_trigger_count_.fetch_add(1, std::memory_order_relaxed);
        (void)collect_with_cause(cause);
    }
}

void Collector::update_watcher_thread() noexcept {
    const bool need_watcher =
        enable_os_memory_pressure_.load(std::memory_order_relaxed) ||
        max_gc_interval_us_.load(std::memory_order_relaxed) > 0;

    std::lock_guard<std::mutex> life_lock(watcher_lifecycle_mutex_);
    if (need_watcher) {
        if (!watcher_running_) {
            {
                std::lock_guard<std::mutex> lock(watcher_mutex_);
                watcher_stop_ = false;
            }
            try {
                watcher_thread_ = std::thread([this]() noexcept { watcher_loop(); });
                watcher_running_ = true;
            } catch (...) {
                watcher_running_ = false;
            }
        } else {
            {
                std::lock_guard<std::mutex> lock(watcher_mutex_);
            }
            watcher_cv_.notify_all();
        }
    } else if (watcher_running_) {
        {
            std::lock_guard<std::mutex> lock(watcher_mutex_);
            watcher_stop_ = true;
        }
        watcher_cv_.notify_all();
        if (watcher_thread_.joinable()) {
            watcher_thread_.join();
        }
        watcher_running_ = false;
    }
}

void Collector::stop_watcher_thread() noexcept {
    std::lock_guard<std::mutex> life_lock(watcher_lifecycle_mutex_);
    if (!watcher_running_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(watcher_mutex_);
        watcher_stop_ = true;
    }
    watcher_cv_.notify_all();
    if (watcher_thread_.joinable()) {
        watcher_thread_.join();
    }
    watcher_running_ = false;
}

void Collector::watcher_loop() noexcept {
    for (;;) {
        std::uint32_t poll_ms = memory_pressure_poll_ms_.load(std::memory_order_relaxed);
        const std::uint64_t max_int_us = max_gc_interval_us_.load(std::memory_order_relaxed);
        if (max_int_us > 0) {
            const std::uint64_t max_int_ms = std::max<std::uint64_t>(1ULL, max_int_us / 1000ULL);
            if (!enable_os_memory_pressure_.load(std::memory_order_relaxed) ||
                max_int_ms < poll_ms) {
                poll_ms = static_cast<std::uint32_t>(std::min<std::uint64_t>(max_int_ms, 60'000ULL));
            }
        }
        if (poll_ms == 0) {
            poll_ms = 250;
        }

        {
            std::unique_lock<std::mutex> lock(watcher_mutex_);
            watcher_cv_.wait_for(lock, std::chrono::milliseconds(poll_ms),
                                 [this]() noexcept { return watcher_stop_; });
            if (watcher_stop_) {
                return;
            }
        }

        const bool poll_os = enable_os_memory_pressure_.load(std::memory_order_relaxed);
        MemoryPressureLevel prev_level =
            static_cast<MemoryPressureLevel>(os_pressure_level_.load(std::memory_order_relaxed));
        if (poll_os) {
            MemoryPressureThresholds t{};
            t.warning_avail_percent = pressure_warning_avail_percent_.load(std::memory_order_relaxed);
            t.critical_avail_percent = pressure_critical_avail_percent_.load(std::memory_order_relaxed);
            const MemoryPressureSnapshot snap = query_os_memory_pressure(t);
            if (snap.valid) {
                cached_rss_bytes_.store(snap.process_rss_bytes, std::memory_order_relaxed);
                os_pressure_level_.store(static_cast<std::uint8_t>(snap.level),
                                         std::memory_order_relaxed);
                if (snap.level != prev_level) {
                    refresh_pacing_target();
                }
            }
        }

        if (collecting_.load(std::memory_order_relaxed)) {
            continue;
        }

        const std::uint64_t now = now_us();
        const std::uint64_t last_end = last_gc_end_us_.load(std::memory_order_relaxed);
        const std::uint64_t elapsed_us = now >= last_end ? (now - last_end) : 0ULL;
        const std::uint64_t cooldown_us = min_gc_interval_us_.load(std::memory_order_relaxed);
        const std::size_t cur_bytes = allocator_.bytes_allocated();
        const std::size_t soft_trig = soft_trigger_bytes_.load(std::memory_order_relaxed);
        const std::uint64_t cached_rss = cached_rss_bytes_.load(std::memory_order_relaxed);
        const MemoryPressureLevel eff_pressure = effective_pressure_level();

        bool should_trigger = false;
        GcTriggerCause cause = GcTriggerCause::OsMemoryPressure;

        if (poll_os || sim_pressure_enabled_.load(std::memory_order_relaxed)) {
            if (eff_pressure == MemoryPressureLevel::Critical && cur_bytes > 0 && elapsed_us >= 2000ULL) {
                should_trigger = true;
                cause = GcTriggerCause::OsMemoryPressure;
            } else if (eff_pressure == MemoryPressureLevel::Warning && cur_bytes > 0 && elapsed_us >= cooldown_us) {
                should_trigger = true;
                cause = GcTriggerCause::OsMemoryPressure;
            } else if (soft_trig > 0 && cached_rss >= soft_trig && cur_bytes > 0 && elapsed_us >= cooldown_us) {
                should_trigger = true;
                cause = GcTriggerCause::SoftMemoryLimit;
            }
        }

        if (!should_trigger && max_int_us > 0 && elapsed_us >= max_int_us) {
            const std::uint64_t cur_total = allocator_.total_bytes_allocated();
            const std::uint64_t last_total = last_gc_total_alloc_bytes_.load(std::memory_order_relaxed);
            const std::size_t last_live = last_live_bytes_.load(std::memory_order_relaxed);
            if (cur_total > last_total || cur_bytes > last_live) {
                should_trigger = true;
                cause = GcTriggerCause::PeriodicTimer;
            }
        }

        if (should_trigger) {
            if (collect_async_with_cause(cause)) {
                auto_trigger_count_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}

void* Collector::allocate(std::size_t size,
                          std::size_t alignment,
                          const TypeDescriptor* desc) noexcept {
    std::uint32_t shard = 0;
    AllocHeader* hdr = allocator_.allocate(size, alignment, desc, &shard);
    if (hdr == nullptr) [[unlikely]] {
        if (oom_collect_retry_.load(std::memory_order_relaxed)) {
            try_oom_recover();
            shard = 0;
            hdr = allocator_.allocate(size, alignment, desc, &shard);
        }
        if (hdr == nullptr) {
            return nullptr;
        }
    }
    if ((shard & SlabAllocator::kAllocSlowPathFlag) != 0) [[unlikely]] {
        if (auto_trigger_active_.load(std::memory_order_relaxed)) {
            maybe_auto_trigger(hdr->block_size, hdr->size_class);
        }
    }
    hdr->birth_cycle = alloc_cycle_.load(std::memory_order_relaxed);
    intake_shards_[shard & (kNumIntakeShards - 1)].stack.push(hdr);
    return hdr->payload;
}

void Collector::abort_allocation(void* payload) noexcept {
    AllocHeader* hdr = SlabAllocator::header_from_payload(payload);
    if (hdr == nullptr) {
        return;
    }
    hdr->state.store(static_cast<std::uint8_t>(AllocState::Aborted),
                     std::memory_order_release);
}

bool Collector::add_root(void** slot) noexcept {
    if (slot == nullptr) {
        return false;
    }
    for (auto& entry : explicit_roots_) {
        void** expected = nullptr;
        if (entry.compare_exchange_strong(expected, slot,
                                          std::memory_order_release,
                                          std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void Collector::remove_root(void** slot) noexcept {
    if (slot == nullptr) {
        return;
    }
    for (auto& entry : explicit_roots_) {
        void** expected = slot;
        if (entry.compare_exchange_strong(expected, nullptr,
                                          std::memory_order_release,
                                          std::memory_order_relaxed)) {
            return;
        }
    }
}

std::size_t Collector::splice_adopted_locked(AllocHeader* adopted) noexcept {
    std::size_t count = 0;
    AllocHeader* cur = adopted;
    while (cur != nullptr) {
        AllocHeader* next = cur->intake_next;
        cur->intake_next = nullptr;
        ++count;

        if (cur->state.load(std::memory_order_acquire) ==
            static_cast<std::uint8_t>(AllocState::Aborted)) {
            // Constructor threw; no destructor should run.
            allocator_.deallocate(cur);
        } else {
            cur->track_prev = nullptr;
            cur->track_next = track_head_;
            if (track_head_ != nullptr) {
                track_head_->track_prev = cur;
            }
            track_head_ = cur;
        }
        cur = next;
    }
    return count;
}

void Collector::unlink_locked(AllocHeader* hdr) noexcept {
    if (hdr->track_prev != nullptr) {
        hdr->track_prev->track_next = hdr->track_next;
    } else if (track_head_ == hdr) {
        track_head_ = hdr->track_next;
    }
    if (hdr->track_next != nullptr) {
        hdr->track_next->track_prev = hdr->track_prev;
    }
    hdr->track_prev = nullptr;
    hdr->track_next = nullptr;
}

#if !defined(_WIN32)
Collector::ForkCycle Collector::start_fork_cycle(bool is_async, GcTriggerCause cause) noexcept {
    ForkCycle cycle{};
    cycle.start_us = now_us();
    cycle.is_async = is_async;
    cycle.cause = cause;

    const std::uint16_t tenuring_threshold = logger_.tenuring_threshold();
    cycle.tenuring_threshold = tenuring_threshold;

    int pipe_fd[2]{-1, -1};
    if (pipe(pipe_fd) != 0) {
        return cycle;
    }

    std::size_t threads_snapshotted = 0;
    std::size_t adopted_objects = 0;
    std::uint64_t suspend_us = 0;
    std::uint64_t fork_us = 0;
    std::uint64_t stw_pause_us = 0;
    std::uint64_t cid = 0;
    pid_t pid = -1;

    {
        // Acquire track_mutex_ BEFORE suspending peer threads so no suspended
        // thread can hold it.
        std::lock_guard<std::mutex> track_lock(track_mutex_);

        volatile int sp_floor_marker = 0;
        const std::uint64_t stw_start = now_us();
        prepare_and_suspend(snapshot_session_, reinterpret_cast<std::uintptr_t>(&sp_floor_marker));
        const std::uint64_t suspend_done = now_us();
        suspend_us = suspend_done - stw_start;
        threads_snapshotted = snapshot_session_.count;

        // Atomically detach all allocations made up to the STW instant across shards.
        AllocHeader* adopted_shards[kNumIntakeShards]{};
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_shards[i] = intake_shards_[i].stack.take_all();
        }

        // Assign cycle ID and advance allocation birth cycle before forking so
        // allocations after resume belong to the next Eden generation.
        cid = cycle_counter_.fetch_add(1, std::memory_order_acq_rel);
        alloc_cycle_.store(static_cast<std::uint32_t>(cid + 1), std::memory_order_relaxed);

        const std::uint64_t fork_start = now_us();
        pid = fork_snapshot_process();
        if (pid == 0) {
            // Forked child process: async-signal-safe, malloc-free tracing only.
#if defined(GRUAGACH_COVERAGE)
            __gcov_reset();
#endif
            close(pipe_fd[0]);
            run_child_collector(pipe_fd[1], adopted_shards, kNumIntakeShards,
                                cid, cycle.tenuring_threshold);
            child_exit(0);
        }

        // Parent: immediately resume all peer threads before doing any I/O or logging.
        resume_and_cleanup(snapshot_session_);
        const std::uint64_t resume_done = now_us();
        fork_us = resume_done - fork_start;
        stw_pause_us = resume_done - stw_start;

        close(pipe_fd[1]);
        if (pid < 0) {
            close(pipe_fd[0]);
            // Re-adopt so allocations are never lost on fork failure.
            for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
                (void)splice_adopted_locked(adopted_shards[i]);
            }
            return cycle;
        }

        // Splice adopted objects into coordinator-owned tracked list.
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_objects += splice_adopted_locked(adopted_shards[i]);
        }
    }

    cycle.pid = pid;
    cycle.read_fd = pipe_fd[0];
    cycle.cycle_id = cid;
    cycle.suspend_us = suspend_us;
    cycle.fork_us = fork_us;
    cycle.stw_pause_us = stw_pause_us;
    cycle.threads_snapshotted = threads_snapshotted;
    cycle.adopted_objects = adopted_objects;
    cycle.valid = true;

    if (logger_.level() != GcLogLevel::Off) {
        GcLogRecord rec{};
        rec.kind = GcLogEventKind::Pause;
        rec.pause.cycle_id = cid;
        rec.pause.uptime_us = uptime_us();
        rec.pause.is_async = is_async;
        rec.pause.cause = cause;
        rec.pause.threads_snapshotted = threads_snapshotted;
        rec.pause.adopted_objects = adopted_objects;
        rec.pause.suspend_us = suspend_us;
        rec.pause.fork_us = fork_us;
        rec.pause.stw_pause_us = stw_pause_us;
        (void)logger_.enqueue(rec);
    }

    return cycle;
}

void Collector::run_child_collector(int write_fd,
                                    AllocHeader* const* adopted_shards,
                                    std::size_t shard_count,
                                    std::uint64_t cycle_id,
                                    std::uint16_t tenuring_threshold) const noexcept {
    const std::uint64_t trace_start = now_us();
    ChildTraceSummary summary{};

    std::size_t total = 0;
    for (AllocHeader* h = track_head_; h != nullptr; h = h->track_next) {
        if (is_active_header(h)) {
            ++total;
        }
    }
    for (std::size_t s = 0; s < shard_count; ++s) {
        for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
            if (is_active_header(h)) {
                ++total;
            }
        }
    }

    if (total == 0) {
        summary.trace_time_us = now_us() - trace_start;
        (void)write_all(write_fd, &summary, sizeof(summary));
        close(write_fd);
        child_exit(0);
    }

    const std::size_t entries_bytes = align_up_8(total * sizeof(TraceEntry));
    const std::size_t marked_bytes = align_up_8(total * sizeof(std::uint8_t));
    const std::size_t worklist_bytes = align_up_8(total * sizeof(std::uint32_t));
    const std::size_t scratch_bytes = entries_bytes + marked_bytes + worklist_bytes;

    void* scratch = mmap(nullptr, scratch_bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (scratch == MAP_FAILED) {
        close(write_fd);
        child_exit(1);
    }

    auto* base = static_cast<std::byte*>(scratch);
    TraceContext ctx{};
    ctx.entries = reinterpret_cast<TraceEntry*>(base);
    ctx.marked = reinterpret_cast<std::uint8_t*>(base + entries_bytes);
    ctx.worklist = reinterpret_cast<std::uint32_t*>(base + entries_bytes + marked_bytes);

    std::size_t idx = 0;
    auto record = [&](AllocHeader* h) noexcept {
        if (!is_active_header(h)) {
            return;
        }
        const auto start = reinterpret_cast<std::uintptr_t>(h->payload);
        const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
        ctx.entries[idx++] = TraceEntry{start, start + span, h};
    };

    for (AllocHeader* h = track_head_; h != nullptr; h = h->track_next) {
        record(h);
    }
    for (std::size_t s = 0; s < shard_count; ++s) {
        for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
            record(h);
        }
    }
    ctx.count = idx;

    if (ctx.count == 0) {
        summary.trace_time_us = now_us() - trace_start;
        (void)write_all(write_fd, &summary, sizeof(summary));
        munmap(scratch, scratch_bytes);
        close(write_fd);
        child_exit(0);
    }

    heapsort_entries(ctx.entries, ctx.count);
    ctx.min_addr = ctx.entries[0].start;
    ctx.max_addr = ctx.entries[ctx.count - 1].end;
    for (std::size_t i = 0; i < ctx.count; ++i) {
        if (ctx.entries[i].end > ctx.max_addr) {
            ctx.max_addr = ctx.entries[i].end;
        }
    }

    // 1. Conservative scan of thread registers and stacks.
    for (std::size_t s = 0; s < snapshot_session_.count; ++s) {
        const ThreadSnapshot& snap = snapshot_session_.snapshots[s];
        if (!snap.valid) {
            continue;
        }
        for (std::size_t r = 0; r < snap.reg_count; ++r) {
            mark_address(ctx, static_cast<std::uintptr_t>(snap.regs[r]));
        }
        std::uintptr_t scan_start = snap.sp;
        if (!snap.is_self && scan_start >= kArm64RedZone) {
            scan_start -= kArm64RedZone;
        }
        if (scan_start < snap.stack_lo) {
            scan_start = snap.stack_lo;
        }
        scan_range_conservative(ctx, scan_start, snap.stack_hi, 0, 0);
    }

    // 2. Explicit GC root slots.
    for (std::size_t i = 0; i < kMaxExplicitRoots; ++i) {
        void** slot = explicit_roots_[i].load(std::memory_order_relaxed);
        if (slot != nullptr) {
            void* target = *slot;
            mark_address(ctx, reinterpret_cast<std::uintptr_t>(target));
        }
    }

    // 3. Conservative scan of main executable DATA/BSS (excluding Collector itself).
    if (config_.scan_globals) {
        const auto self_lo = reinterpret_cast<std::uintptr_t>(this);
        const auto self_hi = self_lo + sizeof(Collector);
        for (std::size_t g = 0; g < global_range_count_; ++g) {
            scan_range_conservative(ctx,
                                    global_ranges_[g].start,
                                    global_ranges_[g].end,
                                    self_lo,
                                    self_hi);
        }
    }

    // 4. Precise C++26-reflection-driven heap graph tracing.
    std::size_t work_head = 0;
    while (work_head < ctx.work_tail) {
        const std::uint32_t obj_idx = ctx.worklist[work_head++];
        const TraceEntry& entry = ctx.entries[obj_idx];
        const AllocHeader* hdr = entry.hdr;
        const TypeDescriptor* desc = hdr->desc;

        if (desc != nullptr && !desc->conservative_scan) {
            const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
            for (std::size_t i = 0; i < desc->ptr_offset_count; ++i) {
                const void* target = nullptr;
                std::memcpy(&target, obj_base + desc->ptr_offsets[i], sizeof(target));
                if (target != nullptr) {
                    mark_address(ctx, reinterpret_cast<std::uintptr_t>(target));
                }
            }
            for (std::size_t i = 0; i < desc->dyn_field_count; ++i) {
                desc->dyn_fields[i].scan(
                    obj_base + desc->dyn_fields[i].offset, &emit_ptr_callback, &ctx);
            }
        } else {
            // Untyped allocations fall back to conservative word scanning.
            scan_range_conservative(ctx, entry.start, entry.end, 0, 0);
        }
    }

    // 5. Compute generational stats & write summary header before unreachable pointers.
    for (std::size_t i = 0; i < ctx.count; ++i) {
        const AllocHeader* hdr = ctx.entries[i].hdr;
        accumulate_gen_stats(summary.gen, hdr->birth_cycle, hdr->block_size,
                             cycle_id, tenuring_threshold, ctx.marked[i] != 0);
    }
    summary.trace_time_us = now_us() - trace_start;
    const bool summary_ok = write_all(write_fd, &summary, sizeof(summary));

    constexpr std::size_t kBatchCap = 256;
    AllocHeader* batch[kBatchCap];
    std::size_t batch_len = 0;

    if (summary_ok) {
        for (std::size_t i = 0; i < ctx.count; ++i) {
            if (ctx.marked[i] != 0) {
                continue;
            }
            batch[batch_len++] = ctx.entries[i].hdr;
            if (batch_len == kBatchCap) {
                if (!write_all(write_fd, batch, batch_len * sizeof(AllocHeader*))) {
                    break;
                }
                batch_len = 0;
            }
        }

        if (batch_len > 0) {
            (void)write_all(write_fd, batch, batch_len * sizeof(AllocHeader*));
        }
    }

    munmap(scratch, scratch_bytes);
    close(write_fd);
    child_exit(0);
}

CollectionStats Collector::finish_cycle_from_pipe(const ForkCycle& cycle) noexcept {
    CollectionStats stats{};
    stats.cycle_id = cycle.cycle_id;
    stats.child_pid = cycle.pid;
    stats.suspend_us = cycle.suspend_us;
    stats.fork_us = cycle.fork_us;
    stats.stw_pause_us = cycle.stw_pause_us;
    stats.threads_snapshotted = cycle.threads_snapshotted;
    stats.adopted_objects = cycle.adopted_objects;

    ChildTraceSummary summary{};
    const bool got_summary = read_exact(cycle.read_fd, &summary, sizeof(summary)) &&
                             summary.magic == ChildTraceSummary::kMagic;
    if (got_summary) {
        stats.trace_time_us = summary.trace_time_us;
        apply_gen_stats(stats, summary.gen);
    }

    AllocHeader* dead_buf[256];
    std::byte partial_buf[sizeof(AllocHeader*)];
    std::size_t partial_len = 0;

    if (got_summary) {
        for (;;) {
            const ssize_t rc = read_some(cycle.read_fd, dead_buf, sizeof(dead_buf));
            if (rc <= 0) {
                break;
            }

            const auto* bytes = reinterpret_cast<const std::byte*>(dead_buf);
            std::size_t offset = 0;
            const std::size_t avail = static_cast<std::size_t>(rc);

            if (partial_len > 0) {
                const std::size_t need = sizeof(AllocHeader*) - partial_len;
                const std::size_t take = avail < need ? avail : need;
                std::memcpy(partial_buf + partial_len, bytes, take);
                partial_len += take;
                offset += take;
                if (partial_len == sizeof(AllocHeader*)) {
                    AllocHeader* hdr = nullptr;
                    std::memcpy(&hdr, partial_buf, sizeof(hdr));
                    partial_len = 0;
                    if (hdr != nullptr && hdr->magic == AllocHeader::kMagic) {
                        std::uint8_t expected = static_cast<std::uint8_t>(AllocState::Active);
                        if (hdr->state.compare_exchange_strong(
                                expected,
                                static_cast<std::uint8_t>(AllocState::PendingDelete),
                                std::memory_order_acq_rel,
                                std::memory_order_relaxed)) {
                            stats.collected_objects += 1;
                            stats.bytes_reclaimed += hdr->block_size;
                            pending_delete_count_.fetch_add(1, std::memory_order_release);
                            pending_deletes_.push(hdr);
                        }
                    }
                }
            }

            const std::size_t remaining = avail - offset;
            const std::size_t full_ptrs = remaining / sizeof(AllocHeader*);
            for (std::size_t i = 0; i < full_ptrs; ++i) {
                AllocHeader* hdr = nullptr;
                std::memcpy(&hdr, bytes + offset + i * sizeof(AllocHeader*), sizeof(hdr));
                if (hdr != nullptr && hdr->magic == AllocHeader::kMagic) {
                    std::uint8_t expected = static_cast<std::uint8_t>(AllocState::Active);
                    if (hdr->state.compare_exchange_strong(
                            expected,
                            static_cast<std::uint8_t>(AllocState::PendingDelete),
                            std::memory_order_acq_rel,
                            std::memory_order_relaxed)) {
                        stats.collected_objects += 1;
                        stats.bytes_reclaimed += hdr->block_size;
                        pending_delete_count_.fetch_add(1, std::memory_order_release);
                        pending_deletes_.push(hdr);
                    }
                }
            }

            const std::size_t consumed = offset + full_ptrs * sizeof(AllocHeader*);
            const std::size_t leftover = avail - consumed;
            if (leftover > 0) {
                std::memcpy(partial_buf, bytes + consumed, leftover);
                partial_len = leftover;
            }
        }
    }

    close(cycle.read_fd);

    int status = 0;
    while (waitpid(cycle.pid, &status, 0) < 0 && errno == EINTR) {
    }

    stats.total_time_us = now_us() - cycle.start_us;
    stats.trigger_cause = cycle.cause;
    stats.pressure_level = effective_pressure_level();
    const std::size_t allocs = allocator_.alloc_count();
    const std::size_t pend = pending_delete_count_.load(std::memory_order_acquire);
    stats.live_objects = allocs > pend ? allocs - pend : 0;

    update_pacing_after_cycle(stats.heap_after_bytes, now_us());
    stats.next_trigger_bytes = next_trigger_bytes_.load(std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        last_stats_ = stats;
    }

    if (logger_.level() != GcLogLevel::Off) {
        GcLogRecord rec{};
        rec.kind = GcLogEventKind::Trace;
        rec.trace.cycle_id = stats.cycle_id;
        rec.trace.uptime_us = uptime_us();
        rec.trace.child_pid = stats.child_pid;
        rec.trace.tenuring_threshold = cycle.tenuring_threshold;
        rec.trace.trace_time_us = stats.trace_time_us;
        rec.trace.collected_objects = stats.collected_objects;
        rec.trace.bytes_reclaimed = stats.bytes_reclaimed;
        rec.trace.heap_before_bytes = stats.heap_before_bytes;
        rec.trace.heap_after_bytes = stats.heap_after_bytes;
        rec.trace.live_objects = stats.live_objects;
        rec.trace.eden = stats.eden;
        rec.trace.survivor = stats.survivor;
        rec.trace.old_gen = stats.old_gen;
        rec.trace.promoted_objects = stats.promoted_objects;
        rec.trace.promoted_bytes = stats.promoted_bytes;
        rec.trace.age_objects = stats.age_objects;
        rec.trace.age_bytes = stats.age_bytes;
        (void)logger_.enqueue(rec);
    }

    return stats;
}

#else

namespace {

WinSnapshot* capture_win_snapshot(AllocHeader* track_head,
                                  AllocHeader* const* adopted_shards,
                                  std::size_t shard_count,
                                  const SnapshotSession& session,
                                  const MemoryRange* global_ranges,
                                  std::size_t global_range_count,
                                  bool scan_globals,
                                  const std::array<std::atomic<void**>, Collector::kMaxExplicitRoots>& explicit_roots,
                                  std::uint64_t start_us,
                                  std::uint64_t stw_start_us) noexcept {
    std::size_t total = 0;
    for (AllocHeader* h = track_head; h != nullptr; h = h->track_next) {
        if (is_active_header(h)) {
            ++total;
        }
    }
    for (std::size_t s = 0; s < shard_count; ++s) {
        for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
            if (is_active_header(h)) {
                ++total;
            }
        }
    }

    auto* snap = static_cast<WinSnapshot*>(
        VirtualAlloc(nullptr, sizeof(WinSnapshot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (snap == nullptr) {
        return nullptr;
    }
    new (snap) WinSnapshot{};
    snap->start_us = start_us;
    if (total == 0) {
        snap->stw_pause_us = now_us() - stw_start_us;
        return snap;
    }
    if (!snap->entries.reserve(total)) {
        snap->release();
        return nullptr;
    }

    std::uintptr_t min_addr = ~std::uintptr_t{0};
    std::uintptr_t max_addr = 0;
    auto record = [&](AllocHeader* h) noexcept {
        if (!is_active_header(h)) {
            return;
        }
        const auto start = reinterpret_cast<std::uintptr_t>(h->payload);
        const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
        const std::uintptr_t end = start + span;
        if (start < min_addr) min_addr = start;
        if (end > max_addr) max_addr = end;
        snap->entries.data[snap->entries.size++] = WinTraceEntry{start, end, h, 0, 0};
    };

    for (AllocHeader* h = track_head; h != nullptr; h = h->track_next) {
        record(h);
    }
    for (std::size_t s = 0; s < shard_count; ++s) {
        for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
            record(h);
        }
    }
    snap->min_addr = min_addr;
    snap->max_addr = max_addr;

    // 1. Capture conservative roots while all peer threads are suspended.
    WinEmitCtx root_ctx{&snap->roots, min_addr, max_addr, true};
    for (const auto& entry : explicit_roots) {
        void** slot = entry.load(std::memory_order_acquire);
        if (slot != nullptr) {
            void* val = nullptr;
            std::memcpy(&val, slot, sizeof(val));
            win_emit_ptr(val, &root_ctx);
        }
    }
    for (std::size_t i = 0; i < session.count; ++i) {
        const ThreadSnapshot& ts = session.snapshots[i];
        if (!ts.valid) {
            continue;
        }
        for (std::size_t r = 0; r < ts.reg_count; ++r) {
            const auto word = static_cast<std::uintptr_t>(ts.regs[r]);
            if (word >= min_addr && word < max_addr) {
                (void)snap->roots.push(word);
            }
        }
        if (ts.stack_hi > ts.stack_lo) {
            win_scan_range(root_ctx, ts.stack_lo, ts.stack_hi);
        }
    }
    if (scan_globals) {
        for (std::size_t g = 0; g < global_range_count; ++g) {
            win_scan_range(root_ctx, global_ranges[g].start, global_ranges[g].end);
        }
    }

    // 2. Capture point-in-time outgoing heap edges (precise reflection or conservative).
    WinEmitCtx edge_ctx{&snap->edges, min_addr, max_addr, true};
    for (std::size_t i = 0; i < snap->entries.size; ++i) {
        WinTraceEntry& entry = snap->entries.data[i];
        const std::size_t begin = snap->edges.size;
        const AllocHeader* hdr = entry.hdr;
        const TypeDescriptor* desc = hdr->desc;

        if (desc != nullptr && !desc->conservative_scan) {
            const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
            for (std::size_t p = 0; p < desc->ptr_offset_count; ++p) {
                const void* target = nullptr;
                std::memcpy(&target, obj_base + desc->ptr_offsets[p], sizeof(target));
                win_emit_ptr(target, &edge_ctx);
            }
            for (std::size_t d = 0; d < desc->dyn_field_count; ++d) {
                desc->dyn_fields[d].scan(
                    obj_base + desc->dyn_fields[d].offset, &win_emit_ptr, &edge_ctx);
            }
        } else {
            win_scan_range(edge_ctx, entry.start, entry.end);
        }
        entry.edge_begin = begin;
        entry.edge_count = snap->edges.size - begin;
    }

    if (!root_ctx.ok || !edge_ctx.ok) {
        snap->release();
        return nullptr;
    }
    snap->stw_pause_us = now_us() - stw_start_us;
    return snap;
}

}  // namespace

#endif  // defined(_WIN32)

CollectionStats Collector::collect() {
    return collect_with_cause(GcTriggerCause::ManualSync);
}

CollectionStats Collector::collect_with_cause(GcTriggerCause cause) {
    wait_for_collection();

    bool expected = false;
    if (!collecting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        return last_stats();
    }

    const std::uint64_t cycle_start_us = now_us();
    CollectionStats stats{};
    stats.trigger_cause = cause;
    stats.pressure_level = effective_pressure_level();
#if defined(_WIN32)
    const std::uint16_t tenuring_threshold = logger_.tenuring_threshold();
    std::uint64_t cid = 0;
    std::uint64_t suspend_us = 0;
    std::uint64_t snap_us = 0;
    std::size_t threads_snapshotted = 0;
    std::size_t adopted_objects = 0;
    WinSnapshot* snap = nullptr;
    {
        std::lock_guard<std::mutex> track_lock(track_mutex_);
        volatile int sp_floor_marker = 0;
        const std::uint64_t stw_start = now_us();
        prepare_and_suspend(snapshot_session_, reinterpret_cast<std::uintptr_t>(&sp_floor_marker));
        const std::uint64_t suspend_done = now_us();
        suspend_us = suspend_done - stw_start;
        threads_snapshotted = snapshot_session_.count;

        AllocHeader* adopted_shards[kNumIntakeShards]{};
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_shards[i] = intake_shards_[i].stack.take_all();
        }
        cid = cycle_counter_.fetch_add(1, std::memory_order_acq_rel);
        alloc_cycle_.store(static_cast<std::uint32_t>(cid + 1), std::memory_order_relaxed);

        const std::uint64_t snap_start = now_us();
        snap = capture_win_snapshot(track_head_, adopted_shards, kNumIntakeShards,
                                    snapshot_session_, global_ranges_, global_range_count_,
                                    config_.scan_globals, explicit_roots_, cycle_start_us, stw_start);
        resume_and_cleanup(snapshot_session_);
        snap_us = now_us() - snap_start;
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_objects += splice_adopted_locked(adopted_shards[i]);
        }
    }
    if (snap != nullptr) {
        if (logger_.level() != GcLogLevel::Off) {
            GcLogRecord rec{};
            rec.kind = GcLogEventKind::Pause;
            rec.pause.cycle_id = cid;
            rec.pause.uptime_us = uptime_us();
            rec.pause.is_async = false;
            rec.pause.cause = cause;
            rec.pause.threads_snapshotted = threads_snapshotted;
            rec.pause.adopted_objects = adopted_objects;
            rec.pause.suspend_us = suspend_us;
            rec.pause.fork_us = snap_us;
            rec.pause.stw_pause_us = snap->stw_pause_us;
            (void)logger_.enqueue(rec);
        }

        const std::uint64_t trace_start = now_us();
        stats.cycle_id = cid;
        stats.child_pid = current_process_id();
        stats.suspend_us = suspend_us;
        stats.fork_us = snap_us;
        stats.stw_pause_us = snap->stw_pause_us;
        stats.threads_snapshotted = threads_snapshotted;
        stats.adopted_objects = adopted_objects;
        GenStatsAccum gen{};
        const std::size_t count = snap->entries.size;
        if (count > 0) {
            VmVec<std::uint8_t> marked{};
            VmVec<std::uint32_t> worklist{};
            if (marked.reserve(count) && worklist.reserve(count)) {
                std::memset(marked.data, 0, count);
                win_heapsort(snap->entries.data, count);
                auto mark_addr = [&](std::uintptr_t addr) noexcept {
                    const std::size_t idx = win_find_entry(snap->entries.data, count, addr);
                    if (idx != kNotFound && marked.data[idx] == 0) {
                        marked.data[idx] = 1;
                        worklist.data[worklist.size++] = static_cast<std::uint32_t>(idx);
                    }
                };
                for (std::size_t i = 0; i < snap->roots.size; ++i) {
                    mark_addr(snap->roots.data[i]);
                }
                std::size_t head = 0;
                while (head < worklist.size) {
                    const WinTraceEntry& e = snap->entries.data[worklist.data[head++]];
                    for (std::size_t k = 0; k < e.edge_count; ++k) {
                        mark_addr(snap->edges.data[e.edge_begin + k]);
                    }
                }
                for (std::size_t i = 0; i < count; ++i) {
                    AllocHeader* hdr = snap->entries.data[i].hdr;
                    const bool survived = (marked.data[i] != 0);
                    accumulate_gen_stats(gen, hdr->birth_cycle, hdr->block_size,
                                         cid, tenuring_threshold, survived);
                    if (!survived) {
                        std::uint8_t exp = static_cast<std::uint8_t>(AllocState::Active);
                        if (hdr->state.compare_exchange_strong(
                                exp, static_cast<std::uint8_t>(AllocState::PendingDelete),
                                std::memory_order_acq_rel, std::memory_order_relaxed)) {
                            stats.collected_objects += 1;
                            stats.bytes_reclaimed += hdr->block_size;
                            pending_delete_count_.fetch_add(1, std::memory_order_release);
                            pending_deletes_.push(hdr);
                        }
                    }
                }
            }
            marked.free_all();
            worklist.free_all();
        }
        stats.trace_time_us = now_us() - trace_start;
        apply_gen_stats(stats, gen);
        stats.total_time_us = now_us() - snap->start_us;
        snap->release();

        if (logger_.level() != GcLogLevel::Off) {
            GcLogRecord rec{};
            rec.kind = GcLogEventKind::Trace;
            rec.trace.cycle_id = stats.cycle_id;
            rec.trace.uptime_us = uptime_us();
            rec.trace.child_pid = stats.child_pid;
            rec.trace.tenuring_threshold = tenuring_threshold;
            rec.trace.trace_time_us = stats.trace_time_us;
            rec.trace.collected_objects = stats.collected_objects;
            rec.trace.bytes_reclaimed = stats.bytes_reclaimed;
            rec.trace.heap_before_bytes = stats.heap_before_bytes;
            rec.trace.heap_after_bytes = stats.heap_after_bytes;
            rec.trace.live_objects = allocator_.alloc_count();
            rec.trace.eden = stats.eden;
            rec.trace.survivor = stats.survivor;
            rec.trace.old_gen = stats.old_gen;
            rec.trace.promoted_objects = stats.promoted_objects;
            rec.trace.promoted_bytes = stats.promoted_bytes;
            rec.trace.age_objects = stats.age_objects;
            rec.trace.age_bytes = stats.age_bytes;
            (void)logger_.enqueue(rec);
        }
    }
#else
    const ForkCycle cycle = start_fork_cycle(false, cause);
    if (cycle.valid) {
        stats = finish_cycle_from_pipe(cycle);
    }
#endif

    collecting_.store(false, std::memory_order_release);
    std::uint64_t delete_us = 0;
    const std::size_t deleted = process_deletes_impl(false, &delete_us);
    stats.delete_time_us = delete_us;
    stats.total_time_us = now_us() - cycle_start_us;
    stats.live_objects = allocator_.alloc_count();
    stats.trigger_cause = cause;
    stats.pressure_level = effective_pressure_level();
    update_pacing_after_cycle(stats.heap_after_bytes, now_us());
    stats.next_trigger_bytes = next_trigger_bytes_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        last_stats_ = stats;
    }
    if (logger_.level() != GcLogLevel::Off) {
        GcLogRecord rec{};
        rec.kind = GcLogEventKind::Dispatch;
        rec.dispatch.cycle_id = stats.cycle_id;
        rec.dispatch.uptime_us = uptime_us();
        rec.dispatch.is_cycle_complete = true;
        rec.dispatch.deleted_objects = deleted;
        rec.dispatch.live_objects = stats.live_objects;
        rec.dispatch.heap_before_bytes = stats.heap_before_bytes;
        rec.dispatch.heap_after_bytes = stats.heap_after_bytes;
        rec.dispatch.stw_pause_us = stats.stw_pause_us;
        rec.dispatch.delete_time_us = stats.delete_time_us;
        rec.dispatch.total_time_us = stats.total_time_us;
        (void)logger_.enqueue(rec);
    }
    return stats;
}

bool Collector::collect_async() {
    return collect_async_with_cause(GcTriggerCause::ManualAsync);
}

bool Collector::collect_async_with_cause(GcTriggerCause cause) {
    std::lock_guard<std::mutex> reaper_lock(reaper_mutex_);
    if (reaper_thread_.joinable()) {
        if (collecting_.load(std::memory_order_acquire)) {
            return false;
        }
        reaper_thread_.join();
    }

    bool expected = false;
    if (!collecting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        return false;
    }

#if defined(_WIN32)
    const std::uint16_t tenuring_threshold = logger_.tenuring_threshold();
    const std::uint64_t start_us = now_us();
    std::uint64_t cid = 0;
    std::uint64_t suspend_us = 0;
    std::uint64_t snap_us = 0;
    std::size_t threads_snapshotted = 0;
    std::size_t adopted_objects = 0;
    WinSnapshot* snap = nullptr;
    {
        std::lock_guard<std::mutex> track_lock(track_mutex_);
        volatile int sp_floor_marker = 0;
        const std::uint64_t stw_start = now_us();
        prepare_and_suspend(snapshot_session_, reinterpret_cast<std::uintptr_t>(&sp_floor_marker));
        const std::uint64_t suspend_done = now_us();
        suspend_us = suspend_done - stw_start;
        threads_snapshotted = snapshot_session_.count;

        AllocHeader* adopted_shards[kNumIntakeShards]{};
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_shards[i] = intake_shards_[i].stack.take_all();
        }
        cid = cycle_counter_.fetch_add(1, std::memory_order_acq_rel);
        alloc_cycle_.store(static_cast<std::uint32_t>(cid + 1), std::memory_order_relaxed);

        const std::uint64_t snap_start = now_us();
        snap = capture_win_snapshot(track_head_, adopted_shards, kNumIntakeShards,
                                    snapshot_session_, global_ranges_, global_range_count_,
                                    config_.scan_globals, explicit_roots_, start_us, stw_start);
        resume_and_cleanup(snapshot_session_);
        snap_us = now_us() - snap_start;
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_objects += splice_adopted_locked(adopted_shards[i]);
        }
    }
    if (snap == nullptr) {
        collecting_.store(false, std::memory_order_release);
        return false;
    }

    if (logger_.level() != GcLogLevel::Off) {
        GcLogRecord rec{};
        rec.kind = GcLogEventKind::Pause;
        rec.pause.cycle_id = cid;
        rec.pause.uptime_us = uptime_us();
        rec.pause.is_async = true;
        rec.pause.cause = cause;
        rec.pause.threads_snapshotted = threads_snapshotted;
        rec.pause.adopted_objects = adopted_objects;
        rec.pause.suspend_us = suspend_us;
        rec.pause.fork_us = snap_us;
        rec.pause.stw_pause_us = snap->stw_pause_us;
        (void)logger_.enqueue(rec);
    }

    reaper_thread_ = std::thread([this, snap, cid, suspend_us, snap_us,
                                  threads_snapshotted, adopted_objects,
                                  tenuring_threshold, cause]() noexcept {
        const std::uint64_t trace_start = now_us();
        CollectionStats stats{};
        stats.cycle_id = cid;
        stats.trigger_cause = cause;
        stats.pressure_level = effective_pressure_level();
        stats.child_pid = current_process_id();
        stats.suspend_us = suspend_us;
        stats.fork_us = snap_us;
        stats.stw_pause_us = snap->stw_pause_us;
        stats.threads_snapshotted = threads_snapshotted;
        stats.adopted_objects = adopted_objects;
        GenStatsAccum gen{};
        const std::size_t count = snap->entries.size;
        if (count > 0) {
            VmVec<std::uint8_t> marked{};
            VmVec<std::uint32_t> worklist{};
            if (marked.reserve(count) && worklist.reserve(count)) {
                std::memset(marked.data, 0, count);
                win_heapsort(snap->entries.data, count);
                auto mark_addr = [&](std::uintptr_t addr) noexcept {
                    const std::size_t idx = win_find_entry(snap->entries.data, count, addr);
                    if (idx != kNotFound && marked.data[idx] == 0) {
                        marked.data[idx] = 1;
                        worklist.data[worklist.size++] = static_cast<std::uint32_t>(idx);
                    }
                };
                for (std::size_t i = 0; i < snap->roots.size; ++i) {
                    mark_addr(snap->roots.data[i]);
                }
                std::size_t head = 0;
                while (head < worklist.size) {
                    const WinTraceEntry& e = snap->entries.data[worklist.data[head++]];
                    for (std::size_t k = 0; k < e.edge_count; ++k) {
                        mark_addr(snap->edges.data[e.edge_begin + k]);
                    }
                }
                for (std::size_t i = 0; i < count; ++i) {
                    AllocHeader* hdr = snap->entries.data[i].hdr;
                    const bool survived = (marked.data[i] != 0);
                    accumulate_gen_stats(gen, hdr->birth_cycle, hdr->block_size,
                                         cid, tenuring_threshold, survived);
                    if (!survived) {
                        std::uint8_t exp = static_cast<std::uint8_t>(AllocState::Active);
                        if (hdr->state.compare_exchange_strong(
                                exp, static_cast<std::uint8_t>(AllocState::PendingDelete),
                                std::memory_order_acq_rel, std::memory_order_relaxed)) {
                            stats.collected_objects += 1;
                            stats.bytes_reclaimed += hdr->block_size;
                            pending_delete_count_.fetch_add(1, std::memory_order_release);
                            pending_deletes_.push(hdr);
                        }
                    }
                }
            }
            marked.free_all();
            worklist.free_all();
        }
        stats.trace_time_us = now_us() - trace_start;
        apply_gen_stats(stats, gen);
        stats.total_time_us = now_us() - snap->start_us;
        snap->release();
        const std::size_t allocs = allocator_.alloc_count();
        const std::size_t pend = pending_delete_count_.load(std::memory_order_acquire);
        stats.live_objects = allocs > pend ? allocs - pend : 0;
        update_pacing_after_cycle(stats.heap_after_bytes, now_us());
        stats.next_trigger_bytes = next_trigger_bytes_.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            last_stats_ = stats;
        }
        if (logger_.level() != GcLogLevel::Off) {
            GcLogRecord rec{};
            rec.kind = GcLogEventKind::Trace;
            rec.trace.cycle_id = stats.cycle_id;
            rec.trace.uptime_us = uptime_us();
            rec.trace.child_pid = stats.child_pid;
            rec.trace.tenuring_threshold = tenuring_threshold;
            rec.trace.trace_time_us = stats.trace_time_us;
            rec.trace.collected_objects = stats.collected_objects;
            rec.trace.bytes_reclaimed = stats.bytes_reclaimed;
            rec.trace.heap_before_bytes = stats.heap_before_bytes;
            rec.trace.heap_after_bytes = stats.heap_after_bytes;
            rec.trace.live_objects = stats.live_objects;
            rec.trace.eden = stats.eden;
            rec.trace.survivor = stats.survivor;
            rec.trace.old_gen = stats.old_gen;
            rec.trace.promoted_objects = stats.promoted_objects;
            rec.trace.promoted_bytes = stats.promoted_bytes;
            rec.trace.age_objects = stats.age_objects;
            rec.trace.age_bytes = stats.age_bytes;
            (void)logger_.enqueue(rec);
        }
        collecting_.store(false, std::memory_order_release);
    });
    return true;
#else
    const ForkCycle cycle = start_fork_cycle(true, cause);
    if (!cycle.valid) {
        collecting_.store(false, std::memory_order_release);
        return false;
    }

    reaper_thread_ = std::thread([this, cycle]() noexcept {
        (void)finish_cycle_from_pipe(cycle);
        collecting_.store(false, std::memory_order_release);
    });
    return true;
#endif
}

void Collector::wait_for_collection() {
    std::lock_guard<std::mutex> reaper_lock(reaper_mutex_);
    if (reaper_thread_.joinable()) {
        reaper_thread_.join();
    }
}

void Collector::destroy_and_deallocate_batch(AllocHeader** headers,
                                             std::size_t count) noexcept {
    if (count == 0) {
        return;
    }
    if (count == 1) {
        AllocHeader* hdr = headers[0];
        if (hdr->desc != nullptr && hdr->desc->destroy != nullptr && hdr->payload != nullptr) {
            hdr->desc->destroy(hdr->payload);
        }
        allocator_.deallocate(hdr);
        allocator_.flush_thread_cache();
        return;
    }

    auto two_phase_linear = [&](AllocHeader* const* order, std::size_t n) noexcept {
        // Phase 1: invoke all destructors while every block in the batch remains mapped.
        for (std::size_t i = 0; i < n; ++i) {
            AllocHeader* hdr = order[i];
            if (hdr->desc != nullptr && hdr->desc->destroy != nullptr && hdr->payload != nullptr) {
                hdr->desc->destroy(hdr->payload);
            }
        }
        // Phase 2: deallocate/unmap all blocks only after every destructor has returned.
        for (std::size_t i = 0; i < n; ++i) {
            allocator_.deallocate(order[i]);
        }
        allocator_.flush_thread_cache();
    };

    bool any_can_ref = false;
    if (config_.ordered_destruction) {
        for (std::size_t i = 0; i < count; ++i) {
            const TypeDescriptor* desc = headers[i]->desc;
            if (desc == nullptr || desc->conservative_scan ||
                desc->ptr_offset_count > 0 || desc->dyn_field_count > 0) {
                any_can_ref = true;
                break;
            }
        }
    }

    if (!any_can_ref) {
        two_phase_linear(headers, count);
        return;
    }

    try {
        struct DeadEntry {
            std::uintptr_t start;
            std::uintptr_t end;
            AllocHeader* hdr;
        };

        std::vector<DeadEntry> entries;
        entries.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            AllocHeader* h = headers[i];
            const auto start = reinterpret_cast<std::uintptr_t>(h->payload);
            const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
            entries.push_back(DeadEntry{start, start + span, h});
        }

        std::sort(entries.begin(), entries.end(),
                  [](const DeadEntry& a, const DeadEntry& b) noexcept {
                      return a.start < b.start;
                  });

        const std::uintptr_t min_addr = entries.front().start;
        std::uintptr_t max_addr = entries.back().end;
        for (const auto& e : entries) {
            if (e.end > max_addr) {
                max_addr = e.end;
            }
        }

        auto find_dead = [&](std::uintptr_t addr) noexcept -> std::size_t {
            if (addr < min_addr || addr >= max_addr) {
                return kNotFound;
            }
            std::size_t lo = 0;
            std::size_t hi = entries.size();
            while (lo < hi) {
                const std::size_t mid = lo + (hi - lo) / 2;
                if (addr < entries[mid].start) {
                    hi = mid;
                } else if (addr >= entries[mid].end) {
                    lo = mid + 1;
                } else {
                    return mid;
                }
            }
            return kNotFound;
        };

        // Build directed edge list u -> v ("u references v, so ~u() must run BEFORE ~v()")
        // using a flat CSR-style adjacency structure for cache efficiency.
        std::vector<std::size_t> adj_offsets(count + 1, 0);
        std::vector<std::uint32_t> adj_targets;
        adj_targets.reserve(count);

        struct EdgeEmitCtx {
            std::vector<std::uint32_t>* targets;
            std::size_t self_idx;
            std::uintptr_t min_addr;
            std::uintptr_t max_addr;
            const std::vector<DeadEntry>* entries;
            bool ok;
        };

        auto emit_edge = [](const void* ptr, void* raw_ctx) noexcept {
            if (ptr == nullptr) {
                return;
            }
            auto* ctx = static_cast<EdgeEmitCtx*>(raw_ctx);
            if (!ctx->ok) {
                return;
            }
            const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
            if (addr < ctx->min_addr || addr >= ctx->max_addr) {
                return;
            }
            std::size_t lo = 0;
            std::size_t hi = ctx->entries->size();
            while (lo < hi) {
                const std::size_t mid = lo + (hi - lo) / 2;
                const auto& e = (*ctx->entries)[mid];
                if (addr < e.start) {
                    hi = mid;
                } else if (addr >= e.end) {
                    lo = mid + 1;
                } else {
                    if (mid != ctx->self_idx) {
                        try {
                            ctx->targets->push_back(static_cast<std::uint32_t>(mid));
                        } catch (...) {
                            ctx->ok = false;
                        }
                    }
                    return;
                }
            }
        };

        for (std::size_t i = 0; i < count; ++i) {
            adj_offsets[i] = adj_targets.size();
            const DeadEntry& entry = entries[i];
            const AllocHeader* hdr = entry.hdr;
            const TypeDescriptor* desc = hdr->desc;
            EdgeEmitCtx ectx{&adj_targets, i, min_addr, max_addr, &entries, true};

            if (desc != nullptr && !desc->conservative_scan) {
                const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                for (std::size_t p = 0; p < desc->ptr_offset_count; ++p) {
                    const void* target = nullptr;
                    std::memcpy(&target, obj_base + desc->ptr_offsets[p], sizeof(target));
                    emit_edge(target, &ectx);
                }
                for (std::size_t d = 0; d < desc->dyn_field_count; ++d) {
                    desc->dyn_fields[d].scan(
                        obj_base + desc->dyn_fields[d].offset, emit_edge, &ectx);
                }
            } else {
                const std::uintptr_t a_start = (entry.start + sizeof(std::uintptr_t) - 1) &
                                               ~(sizeof(std::uintptr_t) - 1);
                const std::uintptr_t a_end = entry.end & ~(sizeof(std::uintptr_t) - 1);
                for (std::uintptr_t addr = a_start; addr + sizeof(std::uintptr_t) <= a_end;
                     addr += sizeof(std::uintptr_t)) {
                    std::uintptr_t word = 0;
                    std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                    const std::size_t target_idx = find_dead(word);
                    if (target_idx != kNotFound && target_idx != i) {
                        adj_targets.push_back(static_cast<std::uint32_t>(target_idx));
                    }
                }
            }

            if (!ectx.ok) {
                two_phase_linear(headers, count);
                return;
            }
        }
        adj_offsets[count] = adj_targets.size();

        if (adj_targets.empty()) {
            two_phase_linear(headers, count);
            return;
        }

        // Iterative Tarjan's SCC algorithm (O(N + E), zero recursion so deep chains
        // never overflow the call stack). Tarjan emits SCCs in reverse topological
        // order (deepest dependees first, upstream referrers last).
        struct TarjanFrame {
            std::uint32_t u;
            std::size_t edge_cursor;
        };

        std::vector<std::uint32_t> disc(count, 0);
        std::vector<std::uint32_t> low(count, 0);
        std::vector<std::uint8_t> on_stack(count, 0);
        std::vector<std::uint32_t> tarjan_stack;
        std::vector<TarjanFrame> call_stack;
        std::vector<std::uint32_t> scc_nodes;
        std::vector<std::pair<std::size_t, std::size_t>> scc_ranges;

        tarjan_stack.reserve(count);
        call_stack.reserve(count);
        scc_nodes.reserve(count);
        scc_ranges.reserve(count);

        std::uint32_t next_disc = 1;
        for (std::size_t start_u = 0; start_u < count; ++start_u) {
            if (disc[start_u] != 0) {
                continue;
            }
            disc[start_u] = next_disc;
            low[start_u] = next_disc;
            ++next_disc;
            tarjan_stack.push_back(static_cast<std::uint32_t>(start_u));
            on_stack[start_u] = 1;
            call_stack.push_back(TarjanFrame{
                static_cast<std::uint32_t>(start_u), adj_offsets[start_u]});

            while (!call_stack.empty()) {
                TarjanFrame& frame = call_stack.back();
                const std::uint32_t u = frame.u;
                const std::size_t edge_end = adj_offsets[u + 1];

                if (frame.edge_cursor < edge_end) {
                    const std::uint32_t v = adj_targets[frame.edge_cursor++];
                    if (disc[v] == 0) {
                        disc[v] = next_disc;
                        low[v] = next_disc;
                        ++next_disc;
                        tarjan_stack.push_back(v);
                        on_stack[v] = 1;
                        call_stack.push_back(TarjanFrame{v, adj_offsets[v]});
                    } else if (on_stack[v] != 0) {
                        if (disc[v] < low[u]) {
                            low[u] = disc[v];
                        }
                    }
                    continue;
                }

                // Finish node u.
                if (low[u] == disc[u]) {
                    const std::size_t begin = scc_nodes.size();
                    for (;;) {
                        const std::uint32_t w = tarjan_stack.back();
                        tarjan_stack.pop_back();
                        on_stack[w] = 0;
                        scc_nodes.push_back(w);
                        if (w == u) {
                            break;
                        }
                    }
                    scc_ranges.emplace_back(begin, scc_nodes.size());
                }

                const std::uint32_t finished_low = low[u];
                call_stack.pop_back();
                if (!call_stack.empty()) {
                    const std::uint32_t parent = call_stack.back().u;
                    if (finished_low < low[parent]) {
                        low[parent] = finished_low;
                    }
                }
            }
        }

        // Reverse SCC order gives referrer-before-dependee topological order.
        // Break cycles deterministically: youngest birth_cycle first, then start addr.
        std::vector<AllocHeader*> order;
        order.reserve(count);
        for (std::size_t r = scc_ranges.size(); r > 0; --r) {
            const auto [begin, end] = scc_ranges[r - 1];
            if (end - begin > 1) {
                std::sort(scc_nodes.begin() + static_cast<std::ptrdiff_t>(begin),
                          scc_nodes.begin() + static_cast<std::ptrdiff_t>(end),
                          [&](std::uint32_t a, std::uint32_t b) noexcept {
                              const std::uint32_t ba = entries[a].hdr->birth_cycle;
                              const std::uint32_t bb = entries[b].hdr->birth_cycle;
                              if (ba != bb) {
                                  return ba > bb;
                              }
                              return entries[a].start < entries[b].start;
                          });
            }
            for (std::size_t k = begin; k < end; ++k) {
                order.push_back(entries[scc_nodes[k]].hdr);
            }
        }

        two_phase_linear(order.data(), order.size());
    } catch (...) {
        // Fallback preserves noexcept and two-phase mapping safety under OOM.
        two_phase_linear(headers, count);
    }
}

std::size_t Collector::process_deletes() noexcept {
    return process_deletes_impl(true, nullptr, 0);
}

std::size_t Collector::process_deletes_bounded(std::size_t max_count) noexcept {
    return process_deletes_impl(true, nullptr, max_count);
}

std::size_t Collector::process_deletes_impl(bool emit_log,
                                            std::uint64_t* out_delete_us,
                                            std::size_t max_count) noexcept {
    AllocHeader* list = nullptr;
    const bool bounded = (max_count > 0 &&
                          max_count < pending_delete_count_.load(std::memory_order_acquire));
    if (!bounded) {
        list = pending_deletes_.take_all();
    } else {
        for (std::size_t i = 0; i < max_count; ++i) {
            AllocHeader* hdr = pending_deletes_.pop();
            if (hdr == nullptr) {
                break;
            }
            hdr->delete_next = list;
            list = hdr;
        }
    }
    if (list == nullptr) {
        if (out_delete_us != nullptr) {
            *out_delete_us = 0;
        }
        return 0;
    }

    const std::uint64_t delete_start = now_us();

    // Unlink all dead headers while holding track_mutex_, then release the lock
    // before invoking user destructors so destructors may safely call collect(),
    // collect_async(), or process_deletes() without self-deadlocking.
    {
        std::lock_guard<std::mutex> track_lock(track_mutex_);
        for (AllocHeader* hdr = list; hdr != nullptr; hdr = hdr->delete_next) {
            pending_delete_count_.fetch_sub(1, std::memory_order_release);
            unlink_locked(hdr);
        }
    }

    constexpr std::size_t kInlineCap = 64;
    AllocHeader* inline_buf[kInlineCap];
    std::vector<AllocHeader*> heap_buf;
    std::size_t inline_len = 0;
    bool use_heap = false;

    while (list != nullptr) {
        AllocHeader* hdr = list;
        list = list->delete_next;
        hdr->delete_next = nullptr;

        if (!use_heap) {
            if (inline_len < kInlineCap) {
                inline_buf[inline_len++] = hdr;
                continue;
            }
            try {
                heap_buf.reserve(kInlineCap * 2);
                heap_buf.insert(heap_buf.end(), inline_buf, inline_buf + inline_len);
                heap_buf.push_back(hdr);
                use_heap = true;
                continue;
            } catch (...) {
                // On OOM, destroy immediately to stay noexcept without leaking.
                if (hdr->desc != nullptr && hdr->desc->destroy != nullptr && hdr->payload != nullptr) {
                    hdr->desc->destroy(hdr->payload);
                }
                allocator_.deallocate(hdr);
                continue;
            }
        }
        try {
            heap_buf.push_back(hdr);
        } catch (...) {
            if (hdr->desc != nullptr && hdr->desc->destroy != nullptr && hdr->payload != nullptr) {
                hdr->desc->destroy(hdr->payload);
            }
            allocator_.deallocate(hdr);
        }
    }

    std::size_t deleted = 0;
    if (use_heap) {
        deleted = heap_buf.size();
        destroy_and_deallocate_batch(heap_buf.data(), deleted);
    } else {
        deleted = inline_len;
        destroy_and_deallocate_batch(inline_buf, deleted);
    }

    const std::uint64_t delete_us = now_us() - delete_start;
    if (out_delete_us != nullptr) {
        *out_delete_us = delete_us;
    }
    if (emit_log && deleted > 0 && logger_.level() != GcLogLevel::Off) {
        const std::uint64_t cur = cycle_counter_.load(std::memory_order_acquire);
        const std::uint64_t cid = cur > 0 ? (cur - 1) : 0;
        GcLogRecord rec{};
        rec.kind = GcLogEventKind::Dispatch;
        rec.dispatch.cycle_id = cid;
        rec.dispatch.uptime_us = uptime_us();
        rec.dispatch.is_cycle_complete = false;
        rec.dispatch.deleted_objects = deleted;
        rec.dispatch.live_objects = allocator_.alloc_count();
        rec.dispatch.delete_time_us = delete_us;
        (void)logger_.enqueue(rec);
    }
    return deleted;
}

std::size_t Collector::drain_all() noexcept {
    return drain_all_impl(false);
}

std::size_t Collector::drain_all_impl(bool is_exit) noexcept {
    wait_for_collection();

    bool expected = false;
    if (!collecting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        return 0;
    }

    const std::uint16_t tenuring_threshold = logger_.tenuring_threshold();
    const std::uint64_t drain_start = now_us();
    const std::uint64_t cur_cycle = cycle_counter_.load(std::memory_order_acquire);
    GenStatsAccum gen{};

    constexpr std::size_t kMaxDrainPasses = 64;
    std::size_t total_drained = 0;

    for (std::size_t pass = 0; pass < kMaxDrainPasses; ++pass) {
        const std::size_t from_pending = process_deletes_impl(false, nullptr);
        total_drained += from_pending;

        AllocHeader* list = nullptr;
        {
            std::lock_guard<std::mutex> track_lock(track_mutex_);
            for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
                AllocHeader* adopted = intake_shards_[i].stack.take_all();
                (void)splice_adopted_locked(adopted);
            }
            list = track_head_;
            track_head_ = nullptr;
        }

        if (list == nullptr) {
            if (from_pending == 0) {
                break;
            }
            continue;
        }

        constexpr std::size_t kInlineCap = 64;
        AllocHeader* inline_buf[kInlineCap];
        std::vector<AllocHeader*> heap_buf;
        std::size_t inline_len = 0;
        bool use_heap = false;

        while (list != nullptr) {
            AllocHeader* hdr = list;
            list = hdr->track_next;
            hdr->track_prev = nullptr;
            hdr->track_next = nullptr;

            std::uint8_t state = hdr->state.load(std::memory_order_acquire);
            if (state == static_cast<std::uint8_t>(AllocState::Active)) {
                if (hdr->state.compare_exchange_strong(
                        state,
                        static_cast<std::uint8_t>(AllocState::PendingDelete),
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    accumulate_gen_stats(gen, hdr->birth_cycle, hdr->block_size,
                                         cur_cycle, tenuring_threshold, false);
                    if (!use_heap) {
                        if (inline_len < kInlineCap) {
                            inline_buf[inline_len++] = hdr;
                            continue;
                        }
                        try {
                            heap_buf.reserve(kInlineCap * 2);
                            heap_buf.insert(heap_buf.end(), inline_buf, inline_buf + inline_len);
                            heap_buf.push_back(hdr);
                            use_heap = true;
                            continue;
                        } catch (...) {
                            if (hdr->desc != nullptr && hdr->desc->destroy != nullptr &&
                                hdr->payload != nullptr) {
                                hdr->desc->destroy(hdr->payload);
                            }
                            allocator_.deallocate(hdr);
                            ++total_drained;
                            continue;
                        }
                    }
                    try {
                        heap_buf.push_back(hdr);
                    } catch (...) {
                        if (hdr->desc != nullptr && hdr->desc->destroy != nullptr &&
                            hdr->payload != nullptr) {
                            hdr->desc->destroy(hdr->payload);
                        }
                        allocator_.deallocate(hdr);
                        ++total_drained;
                    }
                    continue;
                }
            }
            if (state == static_cast<std::uint8_t>(AllocState::Aborted)) {
                allocator_.deallocate(hdr);
            }
        }

        if (use_heap) {
            total_drained += heap_buf.size();
            destroy_and_deallocate_batch(heap_buf.data(), heap_buf.size());
        } else if (inline_len > 0) {
            total_drained += inline_len;
            destroy_and_deallocate_batch(inline_buf, inline_len);
        } else {
            allocator_.flush_thread_cache();
        }
    }

    const std::uint64_t drain_us = now_us() - drain_start;
    if (total_drained > 0) {
        const std::uint64_t cid = cycle_counter_.fetch_add(1, std::memory_order_acq_rel);
        alloc_cycle_.store(static_cast<std::uint32_t>(cid + 1), std::memory_order_relaxed);
        if (logger_.level() != GcLogLevel::Off) {
            GcLogRecord rec{};
            rec.kind = GcLogEventKind::Drain;
            rec.drain.cycle_id = cid;
            rec.drain.uptime_us = uptime_us();
            rec.drain.is_exit = is_exit;
            rec.drain.drained_objects = total_drained;
            rec.drain.heap_before_bytes =
                gen.eden.before_bytes + gen.survivor.before_bytes + gen.old_gen.before_bytes;
            rec.drain.drain_time_us = drain_us;
            rec.drain.eden = gen.eden;
            rec.drain.survivor = gen.survivor;
            rec.drain.old_gen = gen.old_gen;
            (void)logger_.enqueue(rec);
        }
    }

    update_pacing_after_cycle(0, now_us());
    collecting_.store(false, std::memory_order_release);
    return total_drained;
}

CollectionStats Collector::last_stats() const noexcept {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    return last_stats_;
}

}  // namespace gruagach
