#include "gruagach/collector.hpp"

#include <chrono>
#include <cstring>
#include <new>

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

#if !defined(_WIN32)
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

Collector::Collector() noexcept {
    for (auto& slot : explicit_roots_) {
        slot.store(nullptr, std::memory_order_relaxed);
    }
    global_range_count_ = discover_global_ranges(global_ranges_, kMaxGlobalRanges);
}

Collector::~Collector() noexcept {
    if (config_.drain_on_exit) {
        (void)drain_all();
    } else {
        wait_for_collection();
        (void)process_deletes();
    }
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

#if !defined(_WIN32)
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
    wait_for_collection();

    bool expected = false;
    if (!collecting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        return last_stats();
    }

    CollectionStats stats{};
#if defined(_WIN32)
    const std::uint64_t start_us = now_us();
    WinSnapshot* snap = nullptr;
    {
        std::lock_guard<std::mutex> track_lock(track_mutex_);
        volatile int sp_floor_marker = 0;
        const std::uint64_t stw_start = now_us();
        prepare_and_suspend(snapshot_session_, reinterpret_cast<std::uintptr_t>(&sp_floor_marker));

        AllocHeader* adopted_shards[kNumIntakeShards]{};
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_shards[i] = intake_shards_[i].stack.take_all();
        }
        snap = capture_win_snapshot(track_head_, adopted_shards, kNumIntakeShards,
                                    snapshot_session_, global_ranges_, global_range_count_,
                                    config_.scan_globals, explicit_roots_, start_us, stw_start);
        resume_and_cleanup(snapshot_session_);
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            splice_adopted_locked(adopted_shards[i]);
        }
    }
    if (snap != nullptr) {
        stats.child_pid = current_process_id();
        stats.stw_pause_us = snap->stw_pause_us;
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
                    if (marked.data[i] == 0) {
                        AllocHeader* hdr = snap->entries.data[i].hdr;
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
        stats.total_time_us = now_us() - snap->start_us;
        snap->release();
    }
#else
    const ForkCycle cycle = start_fork_cycle();
    if (cycle.valid) {
        stats = finish_cycle_from_pipe(cycle);
    }
#endif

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

#if defined(_WIN32)
    const std::uint64_t start_us = now_us();
    WinSnapshot* snap = nullptr;
    {
        std::lock_guard<std::mutex> track_lock(track_mutex_);
        volatile int sp_floor_marker = 0;
        const std::uint64_t stw_start = now_us();
        prepare_and_suspend(snapshot_session_, reinterpret_cast<std::uintptr_t>(&sp_floor_marker));

        AllocHeader* adopted_shards[kNumIntakeShards]{};
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_shards[i] = intake_shards_[i].stack.take_all();
        }
        snap = capture_win_snapshot(track_head_, adopted_shards, kNumIntakeShards,
                                    snapshot_session_, global_ranges_, global_range_count_,
                                    config_.scan_globals, explicit_roots_, start_us, stw_start);
        resume_and_cleanup(snapshot_session_);
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            splice_adopted_locked(adopted_shards[i]);
        }
    }
    if (snap == nullptr) {
        collecting_.store(false, std::memory_order_release);
        return false;
    }

    reaper_thread_ = std::thread([this, snap]() noexcept {
        CollectionStats stats{};
        stats.child_pid = current_process_id();
        stats.stw_pause_us = snap->stw_pause_us;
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
                    if (marked.data[i] == 0) {
                        AllocHeader* hdr = snap->entries.data[i].hdr;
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
        stats.total_time_us = now_us() - snap->start_us;
        snap->release();
        const std::size_t allocs = allocator_.alloc_count();
        const std::size_t pend = pending_delete_count_.load(std::memory_order_acquire);
        stats.live_objects = allocs > pend ? allocs - pend : 0;
        {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            last_stats_ = stats;
        }
        collecting_.store(false, std::memory_order_release);
    });
    return true;
#else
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
#endif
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

std::size_t Collector::drain_all() noexcept {
    wait_for_collection();

    bool expected = false;
    if (!collecting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        return 0;
    }

    constexpr std::size_t kMaxDrainPasses = 64;
    std::size_t total_drained = 0;

    for (std::size_t pass = 0; pass < kMaxDrainPasses; ++pass) {
        const std::size_t from_pending = process_deletes();
        total_drained += from_pending;

        AllocHeader* list = nullptr;
        {
            std::lock_guard<std::mutex> track_lock(track_mutex_);
            for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
                AllocHeader* adopted = intake_shards_[i].stack.take_all();
                splice_adopted_locked(adopted);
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
                    if (hdr->desc != nullptr && hdr->desc->destroy != nullptr &&
                        hdr->payload != nullptr) {
                        hdr->desc->destroy(hdr->payload);
                    }
                    allocator_.deallocate(hdr);
                    ++total_drained;
                    continue;
                }
            }
            if (state == static_cast<std::uint8_t>(AllocState::Aborted)) {
                allocator_.deallocate(hdr);
            }
        }

        allocator_.flush_thread_cache();
    }

    collecting_.store(false, std::memory_order_release);
    return total_drained;
}

CollectionStats Collector::last_stats() const noexcept {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    return last_stats_;
}

}  // namespace gruagach
