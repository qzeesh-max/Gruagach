#include "gruagach/collector.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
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

namespace gruagach {

namespace {

[[noreturn]] void child_exit(int code) noexcept {
#if defined(GRUAGACH_COVERAGE)
    __gcov_dump();
#endif
    _exit(code);
}

pid_t fork_snapshot_process() noexcept {
#if defined(__linux__)
    // Use raw SYS_clone to bypass glibc pthread_atfork / malloc locks held by
    // signal-parked peer threads.
    return static_cast<pid_t>(syscall(SYS_clone, SIGCHLD, 0, nullptr, nullptr, 0));
#else
    return fork();
#endif
}

std::uint64_t now_us() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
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

bool is_active_header(const AllocHeader* hdr) noexcept {
    return hdr != nullptr &&
           hdr->magic == AllocHeader::kMagic &&
           hdr->payload != nullptr &&
           hdr->state.load(std::memory_order_relaxed) ==
               static_cast<std::uint8_t>(AllocState::Active);
}

// ---------- Child-only async-signal-safe, malloc-free tracer helpers ----------

struct TraceEntry {
    std::uintptr_t start;
    std::uintptr_t end;
    AllocHeader* hdr;
};

inline constexpr std::size_t kNotFound = ~std::size_t{0};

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

void scan_range_conservative(TraceContext& ctx,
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
        std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
        mark_address(ctx, word);
    }
}

std::size_t align_up_8(std::size_t n) noexcept {
    return (n + 7) & ~std::size_t{7};
}

}  // namespace

Collector& Collector::instance() noexcept {
    static Collector s_instance;
    return s_instance;
}

Collector::Collector() noexcept {
    for (auto& slot : explicit_roots_) {
        slot.store(nullptr, std::memory_order_relaxed);
    }
    global_range_count_ = discover_global_ranges(global_ranges_, kMaxGlobalRanges);
}

Collector::~Collector() noexcept {
    wait_for_collection();
    process_deletes();
}

void Collector::configure(const CollectorConfig& config) noexcept {
    config_ = config;
}

void* Collector::allocate(std::size_t size,
                          std::size_t alignment,
                          const TypeDescriptor* desc) noexcept {
    std::uint32_t shard = 0;
    AllocHeader* hdr = allocator_.allocate(size, alignment, desc, &shard);
    if (hdr == nullptr) {
        return nullptr;
    }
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

void Collector::splice_adopted_locked(AllocHeader* adopted) noexcept {
    AllocHeader* cur = adopted;
    while (cur != nullptr) {
        AllocHeader* next = cur->intake_next;
        cur->intake_next = nullptr;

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

Collector::ForkCycle Collector::start_fork_cycle() noexcept {
    ForkCycle cycle{};
    cycle.start_us = now_us();

    int pipe_fd[2]{-1, -1};
    if (pipe(pipe_fd) != 0) {
        return cycle;
    }

    // Acquire track_mutex_ BEFORE suspending peer threads so no suspended
    // thread can hold it.
    std::lock_guard<std::mutex> track_lock(track_mutex_);

    volatile int sp_floor_marker = 0;
    const std::uint64_t stw_start = now_us();
    prepare_and_suspend(snapshot_session_, reinterpret_cast<std::uintptr_t>(&sp_floor_marker));

    // Atomically detach all allocations made up to the STW instant across shards.
    AllocHeader* adopted_shards[kNumIntakeShards]{};
    for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
        adopted_shards[i] = intake_shards_[i].stack.take_all();
    }

    const pid_t pid = fork_snapshot_process();
    if (pid == 0) {
        // Forked child process: async-signal-safe, malloc-free tracing only.
#if defined(GRUAGACH_COVERAGE)
        __gcov_reset();
#endif
        close(pipe_fd[0]);
        run_child_collector(pipe_fd[1], adopted_shards, kNumIntakeShards);
        child_exit(0);
    }

    // Parent: immediately resume all peer threads before doing any I/O.
    resume_and_cleanup(snapshot_session_);
    cycle.stw_pause_us = now_us() - stw_start;

    close(pipe_fd[1]);
    if (pid < 0) {
        close(pipe_fd[0]);
        // Re-adopt so allocations are never lost on fork failure.
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            splice_adopted_locked(adopted_shards[i]);
        }
        return cycle;
    }

    // Splice adopted objects into coordinator-owned tracked list.
    for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
        splice_adopted_locked(adopted_shards[i]);
    }

    cycle.pid = pid;
    cycle.read_fd = pipe_fd[0];
    cycle.valid = true;
    return cycle;
}

void Collector::run_child_collector(int write_fd,
                                    AllocHeader* const* adopted_shards,
                                    std::size_t shard_count) const noexcept {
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

    // 5. Stream unreachable AllocHeader* pointers back to the parent process.
    constexpr std::size_t kBatchCap = 256;
    AllocHeader* batch[kBatchCap];
    std::size_t batch_len = 0;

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

    munmap(scratch, scratch_bytes);
    close(write_fd);
    child_exit(0);
}

CollectionStats Collector::finish_cycle_from_pipe(const ForkCycle& cycle) noexcept {
    CollectionStats stats{};
    stats.child_pid = cycle.pid;
    stats.stw_pause_us = cycle.stw_pause_us;

    AllocHeader* dead_buf[256];
    std::byte partial_buf[sizeof(AllocHeader*)];
    std::size_t partial_len = 0;

    for (;;) {
        const ssize_t rc = read_some(cycle.read_fd, dead_buf, sizeof(dead_buf));
        if (rc == 0) {
            break;
        }
        if (rc < 0) {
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

    close(cycle.read_fd);

    int status = 0;
    while (waitpid(cycle.pid, &status, 0) < 0 && errno == EINTR) {
    }

    stats.total_time_us = now_us() - cycle.start_us;
    const std::size_t allocs = allocator_.alloc_count();
    const std::size_t pend = pending_delete_count_.load(std::memory_order_acquire);
    stats.live_objects = allocs > pend ? allocs - pend : 0;

    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        last_stats_ = stats;
    }
    return stats;
}

CollectionStats Collector::collect() {
    wait_for_collection();

    bool expected = false;
    if (!collecting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        return last_stats();
    }

    const ForkCycle cycle = start_fork_cycle();
    CollectionStats stats{};
    if (cycle.valid) {
        stats = finish_cycle_from_pipe(cycle);
    }

    collecting_.store(false, std::memory_order_release);
    process_deletes();
    stats.live_objects = allocator_.alloc_count();
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        last_stats_ = stats;
    }
    return stats;
}

bool Collector::collect_async() {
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

    const ForkCycle cycle = start_fork_cycle();
    if (!cycle.valid) {
        collecting_.store(false, std::memory_order_release);
        return false;
    }

    reaper_thread_ = std::thread([this, cycle]() noexcept {
        (void)finish_cycle_from_pipe(cycle);
        collecting_.store(false, std::memory_order_release);
    });
    return true;
}

void Collector::wait_for_collection() {
    std::lock_guard<std::mutex> reaper_lock(reaper_mutex_);
    if (reaper_thread_.joinable()) {
        reaper_thread_.join();
    }
}

std::size_t Collector::process_deletes() noexcept {
    AllocHeader* list = pending_deletes_.take_all();
    if (list == nullptr) {
        return 0;
    }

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

    std::size_t deleted = 0;
    while (list != nullptr) {
        AllocHeader* hdr = list;
        list = list->delete_next;
        hdr->delete_next = nullptr;

        if (hdr->desc != nullptr && hdr->desc->destroy != nullptr && hdr->payload != nullptr) {
            hdr->desc->destroy(hdr->payload);
        }
        allocator_.deallocate(hdr);
        ++deleted;
    }
    // Publish reclaimed slots back to central batch lists so worker TLABs can
    // reuse them immediately without extra slab mmaps.
    allocator_.flush_thread_cache();
    return deleted;
}

CollectionStats Collector::last_stats() const noexcept {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    return last_stats_;
}

}  // namespace gruagach
