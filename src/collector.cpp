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

namespace detail {
alignas(64) GRUAGACH_API std::atomic<std::uint8_t> g_card_table[kCardTableSize]{};
}  // namespace detail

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

// ---------- Shared cross-platform BiBOP O(1) directory & bitmap helpers ----------

inline constexpr std::size_t kBiBopGranuleShift = 18;  // 256 KB minimum slab granule
inline constexpr std::size_t kBiBopGranuleSize = std::size_t{1} << kBiBopGranuleShift;
inline constexpr std::size_t kCardSize = std::size_t{1} << detail::kCardShift;  // 512 B

struct BiBopChunkMeta {
    const SlabChunk* chunk = nullptr;
    std::uintptr_t lo = 0;
    std::uintptr_t hi = 0;
    std::uintptr_t slots_start = 0;
    std::uint32_t slot_count = 0;
    std::uint32_t slot_size = 0;
    std::uint32_t mark_bit_base = 0;
    std::uint8_t slot_shift = 0;
    bool is_leaf_slab = false;
};

struct BiBopDirEntry {
    std::uintptr_t granule;
    std::uint32_t chunk_idx_plus1;
};

struct BiBopLargeEntry {
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
    AllocHeader* hdr = nullptr;
};

inline std::size_t next_pow2_sz(std::size_t v) noexcept {
    std::size_t p = 1;
    while (p < v) {
        p <<= 1;
    }
    return p;
}

inline std::size_t hash_granule(std::uintptr_t granule, std::size_t mask) noexcept {
    std::uint64_t h = static_cast<std::uint64_t>(granule);
    h ^= h >> 16;
    h *= 0x45d9f3b3335b369ULL;
    h ^= h >> 16;
    return static_cast<std::size_t>(h) & mask;
}

inline bool bibop_bit_test(const std::uint64_t* bits, std::size_t idx) noexcept {
    return (bits[idx >> 6] & (std::uint64_t{1} << (idx & 63u))) != 0;
}

inline bool bibop_bit_test_and_set(std::uint64_t* bits, std::size_t idx) noexcept {
    const std::uint64_t mask = std::uint64_t{1} << (idx & 63u);
    std::uint64_t& word = bits[idx >> 6];
    const bool already = (word & mask) != 0;
    word |= mask;
    return already;
}

inline void bibop_dir_insert(BiBopDirEntry* dir,
                             std::size_t dir_mask,
                             std::uintptr_t granule,
                             std::uint32_t chunk_idx) noexcept {
    std::size_t slot = hash_granule(granule, dir_mask);
    for (;;) {
        if (dir[slot].chunk_idx_plus1 == 0) {
            dir[slot].granule = granule;
            dir[slot].chunk_idx_plus1 = chunk_idx + 1u;
            return;
        }
        slot = (slot + 1u) & dir_mask;
    }
}

inline void build_bibop_dir(const SlabChunk* chunks_head,
                            BiBopChunkMeta* chunks,
                            std::size_t num_chunks,
                            BiBopDirEntry* dir,
                            std::size_t dir_cap) noexcept {
    std::memset(dir, 0, dir_cap * sizeof(BiBopDirEntry));
    const std::size_t dir_mask = dir_cap - 1u;
    std::uint32_t bit_cursor = 0;
    std::size_t ci = 0;
    for (const SlabChunk* c = chunks_head; c != nullptr && ci < num_chunks; c = c->next, ++ci) {
        const auto lo = reinterpret_cast<std::uintptr_t>(c);
        const auto hi = lo + c->size;
        chunks[ci] = BiBopChunkMeta{
            .chunk = c,
            .lo = lo,
            .hi = hi,
            .slots_start = c->slots_start,
            .slot_count = c->slot_count,
            .slot_size = c->slot_size,
            .mark_bit_base = bit_cursor,
            .slot_shift = c->slot_shift,
            .is_leaf_slab = c->is_leaf_slab,
        };
        bit_cursor += c->slot_count;
        const std::uintptr_t g_first = lo >> kBiBopGranuleShift;
        const std::uintptr_t g_last = (hi > lo ? (hi - 1u) : lo) >> kBiBopGranuleShift;
        for (std::uintptr_t g = g_first; g <= g_last; ++g) {
            bibop_dir_insert(dir, dir_mask, g, static_cast<std::uint32_t>(ci));
        }
    }
}

inline bool bibop_lookup_small(const BiBopDirEntry* dir,
                               std::size_t dir_mask,
                               const BiBopChunkMeta* chunks,
                               std::uintptr_t addr,
                               std::uint32_t& out_ci,
                               std::uint32_t& out_sidx) noexcept {
    if (dir == nullptr) {
        return false;
    }
    const std::uintptr_t granule = addr >> kBiBopGranuleShift;
    std::size_t slot = hash_granule(granule, dir_mask);
    for (;;) {
        const std::uint32_t val = dir[slot].chunk_idx_plus1;
        if (val == 0) {
            return false;
        }
        if (dir[slot].granule == granule) {
            const std::uint32_t ci = val - 1u;
            const BiBopChunkMeta& cm = chunks[ci];
            if (addr >= cm.slots_start && addr < cm.hi) {
                const auto sidx =
                    static_cast<std::uint32_t>((addr - cm.slots_start) >> cm.slot_shift);
                if (sidx < cm.slot_count) {
                    out_ci = ci;
                    out_sidx = sidx;
                    return true;
                }
            }
            // Do not return early: adjacent chunks may share a 256 KB granule
            // when OS mappings are page-aligned rather than granule-aligned.
        }
        slot = (slot + 1u) & dir_mask;
    }
}

inline void bibop_sift_down_large(BiBopLargeEntry* arr, std::size_t start, std::size_t end) noexcept {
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
        const BiBopLargeEntry tmp = arr[root];
        arr[root] = arr[swap_idx];
        arr[swap_idx] = tmp;
        root = swap_idx;
    }
}

inline void bibop_heapsort_large(BiBopLargeEntry* arr, std::size_t n) noexcept {
    if (n < 2) {
        return;
    }
    for (std::size_t i = n / 2; i > 0; --i) {
        bibop_sift_down_large(arr, i - 1, n);
    }
    for (std::size_t end = n; end > 1; --end) {
        const BiBopLargeEntry tmp = arr[0];
        arr[0] = arr[end - 1];
        arr[end - 1] = tmp;
        bibop_sift_down_large(arr, 0, end - 1);
    }
}

inline std::size_t bibop_find_large(const BiBopLargeEntry* arr,
                                    std::size_t n,
                                    std::uintptr_t addr) noexcept {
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

inline bool card_is_dirty_range(std::uintptr_t start, std::uintptr_t end) noexcept {
    if (end <= start) {
        return false;
    }
    std::uintptr_t card_addr = start & ~(kCardSize - 1u);
    while (card_addr < end) {
        const std::size_t idx = (card_addr >> detail::kCardShift) & detail::kCardTableMask;
        if (detail::g_card_table[idx].load(std::memory_order_relaxed) != 0) {
            return true;
        }
        card_addr += kCardSize;
    }
    return false;
}

inline void clear_card_table() noexcept {
    for (std::size_t i = 0; i < detail::kCardTableSize; ++i) {
        detail::g_card_table[i].store(0, std::memory_order_relaxed);
    }
}

struct DeadSortEntry {
    std::uintptr_t start;
    std::uintptr_t end;
    AllocHeader* hdr;
};

inline void dead_sift_down(DeadSortEntry* arr, std::size_t start, std::size_t end) noexcept {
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
        const DeadSortEntry tmp = arr[root];
        arr[root] = arr[swap_idx];
        arr[swap_idx] = tmp;
        root = swap_idx;
    }
}

inline void dead_heapsort(DeadSortEntry* arr, std::size_t n) noexcept {
    if (n < 2) {
        return;
    }
    for (std::size_t i = n / 2; i > 0; --i) {
        dead_sift_down(arr, i - 1, n);
    }
    for (std::size_t end = n; end > 1; --end) {
        const DeadSortEntry tmp = arr[0];
        arr[0] = arr[end - 1];
        arr[end - 1] = tmp;
        dead_sift_down(arr, 0, end - 1);
    }
}

inline std::size_t dead_find_entry(const DeadSortEntry* arr,
                                   std::size_t n,
                                   std::uintptr_t addr) noexcept {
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
    static constexpr std::uint64_t kMagic = 0x4743545241434532ULL;  // "GCTRACE2"
    static constexpr std::uint32_t kTraceFlagPreordered = 1u;
    static constexpr std::uint32_t kTraceFlagMinor = 2u;

    std::uint64_t magic = kMagic;
    std::uint64_t trace_time_us = 0;
    std::uint32_t flags = 0;
    std::uint32_t reserved = 0;
    GenStatsAccum gen{};
};

// AllocHeader is alignas(16), so bit 0 is always free for cycle-continuation tagging
// on the pipe wire without increasing bandwidth (8 bytes per dead object).
inline constexpr std::uintptr_t kWireCycleContinueBit = 1u;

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

// ---------- Child-only async-signal-safe, malloc-free BiBOP helpers ----------

template <typename MarkFn>
GRUAGACH_NO_ASAN void scan_range_conservative_fn(std::uintptr_t start,
                                                 std::uintptr_t end,
                                                 std::uintptr_t skip_lo,
                                                 std::uintptr_t skip_hi,
                                                 MarkFn&& mark_fn) noexcept {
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
        mark_fn(word);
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

struct WinDynSnap {
    AllocHeader* hdr;
    std::size_t edge_begin;
    std::size_t edge_count;
    std::size_t entry_idx;
};

struct WinWatchRegion {
    void* base;
    std::size_t size;
};

struct WinCycleState {
    VmVec<BiBopLargeEntry> large_entries{};
    VmVec<AllocHeader*> young_objs{};
    VmVec<AllocHeader*> unbarriered_old{};
    VmVec<std::uintptr_t> roots{};
    VmVec<WinDynSnap> dyn_snaps{};
    VmVec<std::uintptr_t> dyn_edges{};
    VmVec<WinWatchRegion> ww_regions{};
    const SlabChunk* chunks_head = nullptr;
    std::uintptr_t stw1_min_vm = 0;
    std::uintptr_t stw1_max_vm = 0;
    std::uint64_t cycle_id = 0;
    std::uint64_t start_us = 0;
    std::uint64_t suspend1_us = 0;
    std::uint64_t snap1_us = 0;
    std::uint64_t stw1_pause_us = 0;
    std::size_t threads_snapshotted = 0;
    std::size_t adopted_objects = 0;
    std::size_t peer_count_stw1 = 0;
    std::uint32_t old_cutoff = 0;
    std::uint16_t tenuring_threshold = 4;
    bool is_minor = false;
    GcTriggerCause cause = GcTriggerCause::ManualSync;

    void release() noexcept {
        large_entries.free_all();
        young_objs.free_all();
        unbarriered_old.free_all();
        roots.free_all();
        dyn_snaps.free_all();
        dyn_edges.free_all();
        ww_regions.free_all();
        VirtualFree(this, 0, MEM_RELEASE);
    }
};

struct WinDynHashEntry {
    const AllocHeader* key;
    std::uint32_t snap_idx_plus1;
};

inline std::size_t win_hash_ptr(const AllocHeader* p, std::size_t mask) noexcept {
    std::uint64_t h = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
    h ^= h >> 17;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 31;
    return static_cast<std::size_t>(h) & mask;
}

inline std::size_t win_dyn_hash_find(const WinDynHashEntry* tbl,
                                     std::size_t mask,
                                     const AllocHeader* key) noexcept {
    if (tbl == nullptr || key == nullptr) {
        return kNotFound;
    }
    std::size_t slot = win_hash_ptr(key, mask);
    for (;;) {
        const std::uint32_t v = tbl[slot].snap_idx_plus1;
        if (v == 0) {
            return kNotFound;
        }
        if (tbl[slot].key == key) {
            return v - 1u;
        }
        slot = (slot + 1u) & mask;
    }
}

bool win_is_leaf_descriptor(const TypeDescriptor* desc) noexcept {
    return desc != nullptr && !desc->conservative_scan &&
           desc->ptr_offset_count == 0 && desc->dyn_field_count == 0;
}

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
    register_current_thread_stack();
    inline_root_chunk_.next = nullptr;
    inline_root_chunk_.used.store(0, std::memory_order_relaxed);
    root_chunks_head_.store(&inline_root_chunk_, std::memory_order_relaxed);
    active_root_chunk_.store(&inline_root_chunk_, std::memory_order_relaxed);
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
    detail::RootChunk* chunk = root_chunks_head_.load(std::memory_order_relaxed);
    while (chunk != nullptr) {
        detail::RootChunk* next = chunk->next;
        if (chunk != &inline_root_chunk_) {
            delete chunk;
        }
        chunk = next;
    }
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
    enable_generational_minor_gc_.store(config_.enable_generational_minor_gc,
                                        std::memory_order_relaxed);
    minor_cycles_per_major_.store(config_.minor_cycles_per_major > 0
                                      ? config_.minor_cycles_per_major
                                      : 1u,
                                  std::memory_order_relaxed);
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
        SlabAllocator::is_small_class(size_class)
            ? (SlabAllocator::kTlabBatchSizes[SlabAllocator::base_size_class(size_class)] * block_size)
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
        !SlabAllocator::is_small_class(size_class) ||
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

    const bool gen_on = enable_generational_minor_gc_.load(std::memory_order_relaxed);
    const bool allow_minor =
        gen_on &&
        (cause == GcTriggerCause::HeapThreshold || cause == GcTriggerCause::AllocRate) &&
        old_gen_cutoff_cycle_ > 0 &&
        minor_cycles_since_major_ < minor_cycles_per_major_.load(std::memory_order_relaxed);

    if (mode == AutoCollectMode::Async) {
        if (collect_async_with_cause(cause, allow_minor)) {
            auto_trigger_count_.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        auto_trigger_count_.fetch_add(1, std::memory_order_relaxed);
        (void)collect_with_cause(cause, allow_minor);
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
    struct StackRegGuard {
        StackRegGuard() noexcept { register_current_thread_stack(); }
        ~StackRegGuard() noexcept { unregister_current_thread_stack(); }
    } stack_reg_guard;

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
            const bool gen_on = enable_generational_minor_gc_.load(std::memory_order_relaxed);
            const bool allow_minor =
                gen_on &&
                (cause == GcTriggerCause::PeriodicTimer) &&
                old_gen_cutoff_cycle_ > 0 &&
                minor_cycles_since_major_ < minor_cycles_per_major_.load(std::memory_order_relaxed);
            if (collect_async_with_cause(cause, allow_minor)) {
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

detail::RootSlot* Collector::register_root(void** slot) noexcept {
    if (slot == nullptr) {
        return nullptr;
    }
    if (detail::RootSlot* recycled = free_root_slots_.pop(); recycled != nullptr) {
        recycled->slot_ptr.store(slot, std::memory_order_release);
        return recycled;
    }

    for (;;) {
        detail::RootChunk* chunk = active_root_chunk_.load(std::memory_order_acquire);
        const std::size_t idx = chunk->used.fetch_add(1, std::memory_order_relaxed);
        if (idx < detail::RootChunk::kSlots) {
            detail::RootSlot* rs = &chunk->slots[idx];
            rs->slot_ptr.store(slot, std::memory_order_release);
            return rs;
        }

        std::lock_guard<std::mutex> lk(root_grow_mutex_);
        detail::RootChunk* cur = active_root_chunk_.load(std::memory_order_acquire);
        if (cur != chunk) {
            continue;
        }
        auto* next_chunk = new (std::nothrow) detail::RootChunk();
        if (next_chunk == nullptr) {
            return nullptr;
        }
        next_chunk->slots[0].slot_ptr.store(slot, std::memory_order_relaxed);
        next_chunk->used.store(1, std::memory_order_release);
        next_chunk->next = root_chunks_head_.load(std::memory_order_relaxed);
        root_chunks_head_.store(next_chunk, std::memory_order_release);
        active_root_chunk_.store(next_chunk, std::memory_order_release);
        return &next_chunk->slots[0];
    }
}

void Collector::unregister_root(detail::RootSlot* handle) noexcept {
    if (handle == nullptr) {
        return;
    }
    handle->slot_ptr.store(nullptr, std::memory_order_release);
    free_root_slots_.push(handle);
}

bool Collector::add_root(void** slot) noexcept {
    return register_root(slot) != nullptr;
}

void Collector::remove_root(void** slot) noexcept {
    if (slot == nullptr) {
        return;
    }
    detail::RootChunk* chunk = root_chunks_head_.load(std::memory_order_acquire);
    while (chunk != nullptr) {
        const std::size_t raw_used = chunk->used.load(std::memory_order_acquire);
        const std::size_t limit = raw_used < detail::RootChunk::kSlots
                                      ? raw_used
                                      : detail::RootChunk::kSlots;
        for (std::size_t i = 0; i < limit; ++i) {
            void** expected = slot;
            if (chunk->slots[i].slot_ptr.compare_exchange_strong(
                    expected, nullptr,
                    std::memory_order_release,
                    std::memory_order_relaxed)) {
                free_root_slots_.push(&chunk->slots[i]);
                return;
            }
        }
        chunk = chunk->next;
    }
}

bool Collector::register_module_globals(const void* addr_in_module) noexcept {
    if (addr_in_module == nullptr) {
        return false;
    }
    MemoryRange discovered[64]{};
    const std::size_t n = discover_module_global_ranges(addr_in_module, discovered, 64);
    if (n == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(track_mutex_);
    bool ok = true;
    for (std::size_t i = 0; i < n; ++i) {
        const MemoryRange& r = discovered[i];
        bool exists = false;
        for (std::size_t g = 0; g < global_range_count_; ++g) {
            if (global_ranges_[g].start == r.start && global_ranges_[g].end == r.end) {
                exists = true;
                break;
            }
        }
        if (exists) {
            continue;
        }
        if (global_range_count_ >= kMaxGlobalRanges) {
            ok = false;
            break;
        }
        global_ranges_[global_range_count_++] = r;
    }
    return ok;
}

void Collector::unregister_module_globals(const void* addr_in_module) noexcept {
    if (addr_in_module == nullptr) {
        return;
    }
    MemoryRange discovered[64]{};
    const std::size_t n = discover_module_global_ranges(addr_in_module, discovered, 64);
    if (n == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(track_mutex_);
    std::size_t dst = 0;
    for (std::size_t g = 0; g < global_range_count_; ++g) {
        bool remove = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (global_ranges_[g].start == discovered[i].start &&
                global_ranges_[g].end == discovered[i].end) {
                remove = true;
                break;
            }
        }
        if (!remove) {
            global_ranges_[dst++] = global_ranges_[g];
        }
    }
    global_range_count_ = dst;
}

std::size_t Collector::refresh_global_ranges() noexcept {
    std::lock_guard<std::mutex> lock(track_mutex_);
    global_range_count_ = discover_global_ranges(global_ranges_, kMaxGlobalRanges);
    return global_range_count_;
}

void Collector::track_special_locked(AllocHeader* hdr) noexcept {
    if (hdr == nullptr) {
        return;
    }
    if (!SlabAllocator::is_small_class(hdr->size_class)) {
        try {
            if (large_idx_.find(hdr) == large_idx_.end()) {
                large_idx_.emplace(hdr, large_objs_.size());
                large_objs_.push_back(hdr);
            }
        } catch (...) {
        }
    }
    const TypeDescriptor* desc = hdr->desc;
    const bool is_unbarriered =
        (desc == nullptr) || desc->conservative_scan ||
        desc->has_unbarriered_ptrs || desc->dyn_field_count > 0;
    if (is_unbarriered) {
        try {
            if (unbarriered_idx_.find(hdr) == unbarriered_idx_.end()) {
                unbarriered_idx_.emplace(hdr, unbarriered_objs_.size());
                unbarriered_objs_.push_back(hdr);
            }
        } catch (...) {
        }
    }
}

void Collector::untrack_special_locked(AllocHeader* hdr) noexcept {
    if (hdr == nullptr) {
        return;
    }
    if (!SlabAllocator::is_small_class(hdr->size_class)) {
        if (auto it = large_idx_.find(hdr); it != large_idx_.end()) {
            const std::size_t idx = it->second;
            const std::size_t last = large_objs_.size() - 1;
            if (idx != last) {
                AllocHeader* moved = large_objs_[last];
                large_objs_[idx] = moved;
                large_idx_[moved] = idx;
            }
            large_objs_.pop_back();
            large_idx_.erase(it);
        }
    }
    const TypeDescriptor* desc = hdr->desc;
    const bool is_unbarriered =
        (desc == nullptr) || desc->conservative_scan ||
        desc->has_unbarriered_ptrs || desc->dyn_field_count > 0;
    if (is_unbarriered) {
        if (auto it = unbarriered_idx_.find(hdr); it != unbarriered_idx_.end()) {
            const std::size_t idx = it->second;
            const std::size_t last = unbarriered_objs_.size() - 1;
            if (idx != last) {
                AllocHeader* moved = unbarriered_objs_[last];
                unbarriered_objs_[idx] = moved;
                unbarriered_idx_[moved] = idx;
            }
            unbarriered_objs_.pop_back();
            unbarriered_idx_.erase(it);
        }
    }
}

void Collector::clear_special_locked() noexcept {
    large_objs_.clear();
    large_idx_.clear();
    unbarriered_objs_.clear();
    unbarriered_idx_.clear();
}

void Collector::promote_young_to_old_locked(std::uint32_t new_cutoff) noexcept {
    if (young_track_head_ != nullptr) {
        young_track_tail_->track_next = old_track_head_;
        if (old_track_head_ != nullptr) {
            old_track_head_->track_prev = young_track_tail_;
        }
        old_track_head_ = young_track_head_;
        young_track_head_ = nullptr;
        young_track_tail_ = nullptr;
    }
    old_gen_cutoff_cycle_ = new_cutoff;
    minor_cycles_since_major_ = 0;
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
            cur->reserved_flags |= AllocHeader::kFlagTracked;
            cur->track_prev = nullptr;
            cur->track_next = young_track_head_;
            if (young_track_head_ != nullptr) {
                young_track_head_->track_prev = cur;
            } else {
                young_track_tail_ = cur;
            }
            young_track_head_ = cur;
            track_special_locked(cur);
#if defined(_WIN32)
            win_track_special_locked(cur);
#endif
        }
        cur = next;
    }
    return count;
}

void Collector::unlink_locked(AllocHeader* hdr) noexcept {
    hdr->reserved_flags &= ~AllocHeader::kFlagTracked;
    untrack_special_locked(hdr);
#if defined(_WIN32)
    win_untrack_special_locked(hdr);
#endif
    if (hdr == young_track_tail_) {
        young_track_tail_ = hdr->track_prev;
    }
    if (hdr->track_prev != nullptr) {
        hdr->track_prev->track_next = hdr->track_next;
    } else if (young_track_head_ == hdr) {
        young_track_head_ = hdr->track_next;
    } else if (old_track_head_ == hdr) {
        old_track_head_ = hdr->track_next;
    }
    if (hdr->track_next != nullptr) {
        hdr->track_next->track_prev = hdr->track_prev;
    }
    hdr->track_prev = nullptr;
    hdr->track_next = nullptr;
}

#if !defined(_WIN32)
Collector::ForkCycle Collector::start_fork_cycle(bool is_async,
                                                 GcTriggerCause cause,
                                                 bool is_minor) noexcept {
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
    bool effective_minor = false;
    pid_t pid = -1;

    {
        // Acquire track_mutex_ BEFORE suspending peer threads so no suspended
        // thread can hold it.
        std::lock_guard<std::mutex> track_lock(track_mutex_);
        const std::uint32_t old_cutoff = old_gen_cutoff_cycle_;
        effective_minor = is_minor && (old_cutoff > 0);
        const SlabChunk* chunks_head = allocator_.slab_chunks_head();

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
                                chunks_head, cid, cycle.tenuring_threshold,
                                effective_minor, old_cutoff);
            child_exit(0);
        }

        // On Major GC, clear sticky card table BEFORE resuming mutators so no
        // post-resume Old->Young store can be dropped.
        if (pid > 0 && !effective_minor) {
            clear_card_table();
        }

        // Parent: immediately resume all peer threads before doing any I/O or logging.
        resume_and_cleanup(snapshot_session_);
        const std::uint64_t resume_done = now_us();
        fork_us = resume_done - fork_start;
        stw_pause_us = resume_done - stw_start;

        close(pipe_fd[1]);
        if (pid < 0) {
            close(pipe_fd[0]);
            for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
                (void)splice_adopted_locked(adopted_shards[i]);
            }
            return cycle;
        }

        // Splice adopted objects into coordinator-owned Young list.
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_objects += splice_adopted_locked(adopted_shards[i]);
        }
        if (!effective_minor) {
            promote_young_to_old_locked(static_cast<std::uint32_t>(cid + 1));
        } else {
            ++minor_cycles_since_major_;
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
    cycle.is_minor = effective_minor;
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
                                    const SlabChunk* chunks_head,
                                    std::uint64_t cycle_id,
                                    std::uint16_t tenuring_threshold,
                                    bool is_minor,
                                    std::uint32_t old_cutoff) const noexcept {
    const std::uint64_t trace_start = now_us();
    ChildTraceSummary summary{};
    if (is_minor) {
        summary.flags |= ChildTraceSummary::kTraceFlagMinor;
    }

    // 1. Measure BiBOP slab directory & large object table sizes (zero heap alloc).
    std::size_t num_chunks = 0;
    std::size_t total_bits = 0;
    std::size_t total_granules = 0;
    std::size_t max_non_leaf_slots = 0;
    for (const SlabChunk* c = chunks_head; c != nullptr; c = c->next) {
        ++num_chunks;
        total_bits += c->slot_count;
        if (!c->is_leaf_slab) {
            max_non_leaf_slots += c->slot_count;
        }
        const auto lo = reinterpret_cast<std::uintptr_t>(c);
        const auto hi = lo + c->size;
        const std::uintptr_t g0 = lo >> kBiBopGranuleShift;
        const std::uintptr_t g1 = (hi > lo ? (hi - 1u) : lo) >> kBiBopGranuleShift;
        total_granules += (g1 - g0 + 1u);
    }

    std::size_t large_cap = large_objs_.size();
    for (std::size_t s = 0; s < shard_count; ++s) {
        for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
            if (is_active_header(h) && !SlabAllocator::is_small_class(h->size_class)) {
                ++large_cap;
            }
        }
    }

    if (total_bits == 0 && large_cap == 0) {
        summary.trace_time_us = now_us() - trace_start;
        (void)write_all(write_fd, &summary, sizeof(summary));
        close(write_fd);
        child_exit(0);
    }

    const std::size_t dir_cap = num_chunks > 0 ? next_pow2_sz(std::max<std::size_t>(512, total_granules * 4)) : 0;
    const std::size_t dir_mask = dir_cap > 0 ? (dir_cap - 1u) : 0;
    const std::size_t mark_words = (total_bits + 63u) / 64u;
    const std::size_t large_mark_words = (large_cap + 63u) / 64u;
    const std::size_t max_work = max_non_leaf_slots + large_cap + 1u;
    const std::size_t max_dead = total_bits + large_cap + 1u;

    const std::size_t chunks_bytes = align_up_8(num_chunks * sizeof(BiBopChunkMeta));
    const std::size_t dir_bytes = align_up_8(dir_cap * sizeof(BiBopDirEntry));
    const std::size_t mark_bytes = align_up_8(mark_words * sizeof(std::uint64_t));
    const std::size_t adopted_bytes = align_up_8(mark_words * sizeof(std::uint64_t));
    const std::size_t large_bytes = align_up_8(large_cap * sizeof(BiBopLargeEntry));
    const std::size_t large_mark_bytes = align_up_8(large_mark_words * sizeof(std::uint64_t));
    const std::size_t work_bytes = align_up_8(max_work * sizeof(AllocHeader*));
    const std::size_t dead_bytes = align_up_8(max_dead * sizeof(AllocHeader*));
    const std::size_t scratch_bytes = chunks_bytes + dir_bytes + mark_bytes + adopted_bytes +
                                      large_bytes + large_mark_bytes + work_bytes + dead_bytes;

    void* scratch = mmap(nullptr, scratch_bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (scratch == MAP_FAILED) {
        close(write_fd);
        child_exit(1);
    }

    std::byte* p = static_cast<std::byte*>(scratch);
    auto* chunks = reinterpret_cast<BiBopChunkMeta*>(p); p += chunks_bytes;
    auto* dir = reinterpret_cast<BiBopDirEntry*>(p); p += dir_bytes;
    auto* mark_bits = reinterpret_cast<std::uint64_t*>(p); p += mark_bytes;
    auto* adopted_bits = reinterpret_cast<std::uint64_t*>(p); p += adopted_bytes;
    auto* large_entries = reinterpret_cast<BiBopLargeEntry*>(p); p += large_bytes;
    auto* large_mark_bits = reinterpret_cast<std::uint64_t*>(p); p += large_mark_bytes;
    auto** worklist = reinterpret_cast<AllocHeader**>(p); p += work_bytes;
    auto** dead_list = reinterpret_cast<AllocHeader**>(p);

    if (num_chunks > 0) {
        build_bibop_dir(chunks_head, chunks, num_chunks, dir, dir_cap);
    }

    std::size_t large_count = 0;
    auto record_large = [&](AllocHeader* h) noexcept {
        if (!is_active_header(h) || SlabAllocator::is_small_class(h->size_class)) {
            return;
        }
        const auto start = reinterpret_cast<std::uintptr_t>(h->payload);
        const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
        large_entries[large_count++] = BiBopLargeEntry{start, start + span, h};
    };
    for (AllocHeader* h : large_objs_) {
        record_large(h);
    }
    for (std::size_t s = 0; s < shard_count; ++s) {
        for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
            record_large(h);
        }
    }
    std::uintptr_t large_min = ~std::uintptr_t{0};
    std::uintptr_t large_max = 0;
    if (large_count > 0) {
        bibop_heapsort_large(large_entries, large_count);
        large_min = large_entries[0].start;
        for (std::size_t i = 0; i < large_count; ++i) {
            if (large_entries[i].end > large_max) {
                large_max = large_entries[i].end;
            }
        }
    }

    // Tag small objects in adopted_shards inside private mmap bitmap (zero CoW on parent headers).
    if (num_chunks > 0) {
        for (std::size_t s = 0; s < shard_count; ++s) {
            for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
                if (!is_active_header(h) || !SlabAllocator::is_small_class(h->size_class)) {
                    continue;
                }
                std::uint32_t ci = 0;
                std::uint32_t sidx = 0;
                if (bibop_lookup_small(dir, dir_mask, chunks,
                                       reinterpret_cast<std::uintptr_t>(h->payload), ci, sidx)) {
                    (void)bibop_bit_test_and_set(
                        adopted_bits, static_cast<std::size_t>(chunks[ci].mark_bit_base) + sidx);
                }
            }
        }
    }

    std::size_t work_tail = 0;
    auto mark_address = [&](std::uintptr_t addr) noexcept {
        if (addr == 0) {
            return;
        }
        if (num_chunks > 0) {
            std::uint32_t ci = 0;
            std::uint32_t sidx = 0;
            if (bibop_lookup_small(dir, dir_mask, chunks, addr, ci, sidx)) {
                const BiBopChunkMeta& cm = chunks[ci];
                auto* hdr = reinterpret_cast<AllocHeader*>(
                    cm.slots_start + (static_cast<std::size_t>(sidx) << cm.slot_shift));
                if (!is_active_header(hdr)) {
                    return;
                }
                const auto p_start = reinterpret_cast<std::uintptr_t>(hdr->payload);
                const std::size_t p_span = hdr->payload_size > 0 ? hdr->payload_size : 1;
                if (addr < p_start || addr >= p_start + p_span) {
                    return;
                }
                const std::size_t bidx = static_cast<std::size_t>(cm.mark_bit_base) + sidx;
                if ((hdr->reserved_flags & AllocHeader::kFlagTracked) == 0 &&
                    !bibop_bit_test(adopted_bits, bidx)) {
                    return;
                }
                if (is_minor && hdr->birth_cycle < old_cutoff) {
                    return;
                }
                if (!bibop_bit_test_and_set(mark_bits, bidx) && !cm.is_leaf_slab) {
                    worklist[work_tail++] = hdr;
                }
                return;
            }
        }
        if (large_count > 0 && addr >= large_min && addr < large_max) {
            const std::size_t li = bibop_find_large(large_entries, large_count, addr);
            if (li == kNotFound) {
                return;
            }
            AllocHeader* hdr = large_entries[li].hdr;
            if (is_minor && hdr->birth_cycle < old_cutoff) {
                return;
            }
            if (!bibop_bit_test_and_set(large_mark_bits, li)) {
                const TypeDescriptor* desc = hdr->desc;
                if (desc == nullptr || !desc->is_leaf) {
                    worklist[work_tail++] = hdr;
                }
            }
        }
    };

    struct ChildMarkCtx {
        decltype(&mark_address) fn;
    };
    auto emit_mark_cb = [](const void* ptr, void* raw_ctx) noexcept {
        if (ptr != nullptr) {
            (*static_cast<ChildMarkCtx*>(raw_ctx)->fn)(reinterpret_cast<std::uintptr_t>(ptr));
        }
    };
    ChildMarkCtx mctx{&mark_address};

    auto scan_header_refs = [&](const AllocHeader* hdr) noexcept {
        const TypeDescriptor* desc = hdr->desc;
        if (desc != nullptr && !desc->conservative_scan) {
            const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
            for (std::size_t i = 0; i < desc->ptr_offset_count; ++i) {
                const void* target = nullptr;
                std::memcpy(&target, obj_base + desc->ptr_offsets[i], sizeof(target));
                if (target != nullptr) {
                    mark_address(reinterpret_cast<std::uintptr_t>(target));
                }
            }
            for (std::size_t i = 0; i < desc->dyn_field_count; ++i) {
                desc->dyn_fields[i].scan(
                    obj_base + desc->dyn_fields[i].offset, emit_mark_cb, &mctx);
            }
        } else {
            const auto s = reinterpret_cast<std::uintptr_t>(hdr->payload);
            const std::size_t span = hdr->payload_size > 0 ? hdr->payload_size : 1;
            scan_range_conservative_fn(s, s + span, 0, 0, mark_address);
        }
    };

    // 2. Conservative scan of thread registers and stacks.
    for (std::size_t s = 0; s < snapshot_session_.count; ++s) {
        const ThreadSnapshot& snap = snapshot_session_.snapshots[s];
        if (!snap.valid) {
            continue;
        }
        for (std::size_t r = 0; r < snap.reg_count; ++r) {
            mark_address(static_cast<std::uintptr_t>(snap.regs[r]));
        }
        std::uintptr_t scan_start = snap.sp;
        if (!snap.is_self && scan_start >= kArm64RedZone) {
            scan_start -= kArm64RedZone;
        }
        if (scan_start < snap.stack_lo) {
            scan_start = snap.stack_lo;
        }
        scan_range_conservative_fn(scan_start, snap.stack_hi, 0, 0, mark_address);
    }

    // 3. Explicit GC root slots (lock-free growable chunk list).
    for (const detail::RootChunk* chunk = root_chunks_head_.load(std::memory_order_acquire);
         chunk != nullptr; chunk = chunk->next) {
        const std::size_t raw_used = chunk->used.load(std::memory_order_acquire);
        const std::size_t limit = raw_used < detail::RootChunk::kSlots
                                      ? raw_used
                                      : detail::RootChunk::kSlots;
        for (std::size_t i = 0; i < limit; ++i) {
            void** slot = chunk->slots[i].slot_ptr.load(std::memory_order_relaxed);
            if (slot != nullptr) {
                void* target = *slot;
                mark_address(reinterpret_cast<std::uintptr_t>(target));
            }
        }
    }

    // 4. Conservative scan of main executable DATA/BSS (excluding Collector itself).
    if (config_.scan_globals) {
        const auto self_lo = reinterpret_cast<std::uintptr_t>(this);
        const auto self_hi = self_lo + sizeof(Collector);
        for (std::size_t g = 0; g < global_range_count_; ++g) {
            scan_range_conservative_fn(global_ranges_[g].start,
                                       global_ranges_[g].end,
                                       self_lo,
                                       self_hi,
                                       mark_address);
        }
    }

    // 5. Minor GC remembered-set roots: dirty cards in non-leaf slabs/large + unbarriered Old objects.
    if (is_minor) {
        for (std::size_t ci = 0; ci < num_chunks; ++ci) {
            const BiBopChunkMeta& cm = chunks[ci];
            if (cm.is_leaf_slab || cm.slot_count == 0) {
                continue;
            }
            std::uintptr_t card_addr = cm.slots_start & ~(kCardSize - 1u);
            while (card_addr < cm.hi) {
                const std::size_t idx = (card_addr >> detail::kCardShift) & detail::kCardTableMask;
                if ((idx & 7u) == 0u && idx + 8u <= detail::kCardTableSize &&
                    card_addr + 8u * kCardSize <= cm.hi) {
                    std::uint8_t any = 0;
                    for (std::size_t k = 0; k < 8u; ++k) {
                        any |= detail::g_card_table[idx + k].load(std::memory_order_relaxed);
                    }
                    if (any == 0) {
                        card_addr += 8u * kCardSize;
                        continue;
                    }
                }
                if (detail::g_card_table[idx].load(std::memory_order_relaxed) != 0) {
                    const std::uintptr_t card_end =
                        std::min<std::uintptr_t>(cm.hi, card_addr + kCardSize);
                    const std::uint32_t s_begin =
                        card_addr > cm.slots_start
                            ? static_cast<std::uint32_t>((card_addr - cm.slots_start) >> cm.slot_shift)
                            : 0u;
                    const std::uint32_t s_end = std::min<std::uint32_t>(
                        cm.slot_count,
                        static_cast<std::uint32_t>((card_end - 1u - cm.slots_start) >> cm.slot_shift) + 1u);
                    for (std::uint32_t sidx = s_begin; sidx < s_end; ++sidx) {
                        const auto* hdr = reinterpret_cast<const AllocHeader*>(
                            cm.slots_start + (static_cast<std::size_t>(sidx) << cm.slot_shift));
                        if (!is_active_header(hdr) ||
                            (hdr->reserved_flags & AllocHeader::kFlagTracked) == 0 ||
                            hdr->birth_cycle >= old_cutoff) {
                            continue;
                        }
                        const TypeDescriptor* desc = hdr->desc;
                        if (desc != nullptr && !desc->conservative_scan && !desc->is_leaf &&
                            !desc->has_unbarriered_ptrs && desc->dyn_field_count == 0) {
                            const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                            for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                                const void* target = nullptr;
                                std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                                if (target != nullptr) {
                                    mark_address(reinterpret_cast<std::uintptr_t>(target));
                                }
                            }
                        }
                    }
                }
                card_addr += kCardSize;
            }
        }
        for (std::size_t li = 0; li < large_count; ++li) {
            const BiBopLargeEntry& le = large_entries[li];
            const AllocHeader* hdr = le.hdr;
            if (hdr->birth_cycle >= old_cutoff) {
                continue;
            }
            const TypeDescriptor* desc = hdr->desc;
            if (desc != nullptr && !desc->conservative_scan && !desc->is_leaf &&
                !desc->has_unbarriered_ptrs && desc->dyn_field_count == 0) {
                if (card_is_dirty_range(le.start, le.end)) {
                    const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                    for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                        const void* target = nullptr;
                        std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                        if (target != nullptr) {
                            mark_address(reinterpret_cast<std::uintptr_t>(target));
                        }
                    }
                }
            }
        }
        for (const AllocHeader* h : unbarriered_objs_) {
            if (is_active_header(h) && h->birth_cycle < old_cutoff) {
                scan_header_refs(h);
            }
        }
    }

    // 6. Precise C++26-reflection-driven BFS heap graph tracing (zero binary searches).
    std::size_t work_head = 0;
    while (work_head < work_tail) {
        const AllocHeader* hdr = worklist[work_head++];
        scan_header_refs(hdr);
    }

    // 7. Sweep: Major scans slabs + large; Minor scans ONLY Young list + adopted_shards.
    std::size_t dead_count = 0;
    bool any_can_ref = false;

    auto handle_swept = [&](AllocHeader* hdr, bool survived) noexcept {
        accumulate_gen_stats(summary.gen, hdr->birth_cycle, hdr->block_size,
                             cycle_id, tenuring_threshold, survived);
        if (!survived) {
            dead_list[dead_count++] = hdr;
            if (config_.ordered_destruction && !any_can_ref) {
                const TypeDescriptor* desc = hdr->desc;
                if (desc == nullptr || desc->conservative_scan || !desc->is_leaf) {
                    any_can_ref = true;
                }
            }
        }
    };

    if (!is_minor) {
        for (std::size_t ci = 0; ci < num_chunks; ++ci) {
            const BiBopChunkMeta& cm = chunks[ci];
            for (std::uint32_t sidx = 0; sidx < cm.slot_count; ++sidx) {
                auto* hdr = reinterpret_cast<AllocHeader*>(
                    cm.slots_start + (static_cast<std::size_t>(sidx) << cm.slot_shift));
                if (!is_active_header(hdr)) {
                    continue;
                }
                const std::size_t bidx = static_cast<std::size_t>(cm.mark_bit_base) + sidx;
                if ((hdr->reserved_flags & AllocHeader::kFlagTracked) == 0 &&
                    !bibop_bit_test(adopted_bits, bidx)) {
                    continue;
                }
                handle_swept(hdr, bibop_bit_test(mark_bits, bidx));
            }
        }
        for (std::size_t li = 0; li < large_count; ++li) {
            handle_swept(large_entries[li].hdr, bibop_bit_test(large_mark_bits, li));
        }
    } else {
        auto sweep_young_hdr = [&](AllocHeader* hdr) noexcept {
            if (!is_active_header(hdr) || hdr->birth_cycle < old_cutoff) {
                return;
            }
            bool survived = false;
            if (SlabAllocator::is_small_class(hdr->size_class)) {
                std::uint32_t ci = 0;
                std::uint32_t sidx = 0;
                if (bibop_lookup_small(dir, dir_mask, chunks,
                                       reinterpret_cast<std::uintptr_t>(hdr->payload), ci, sidx)) {
                    survived = bibop_bit_test(
                        mark_bits, static_cast<std::size_t>(chunks[ci].mark_bit_base) + sidx);
                }
            } else if (large_count > 0) {
                const std::size_t li = bibop_find_large(
                    large_entries, large_count, reinterpret_cast<std::uintptr_t>(hdr->payload));
                if (li != kNotFound) {
                    survived = bibop_bit_test(large_mark_bits, li);
                }
            }
            handle_swept(hdr, survived);
        };
        for (AllocHeader* h = young_track_head_; h != nullptr; h = h->track_next) {
            sweep_young_hdr(h);
        }
        for (std::size_t s = 0; s < shard_count; ++s) {
            for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
                sweep_young_hdr(h);
            }
        }
    }

    constexpr std::size_t kBatchCap = 256;
    std::uintptr_t batch[kBatchCap];
    std::size_t batch_len = 0;

    auto flush_batch = [&]() noexcept -> bool {
        if (batch_len == 0) {
            return true;
        }
        const bool ok = write_all(write_fd, batch, batch_len * sizeof(std::uintptr_t));
        batch_len = 0;
        return ok;
    };

    auto emit_wire = [&](AllocHeader* hdr, bool cycle_cont) noexcept -> bool {
        std::uintptr_t word = reinterpret_cast<std::uintptr_t>(hdr);
        if (cycle_cont) {
            word |= kWireCycleContinueBit;
        }
        batch[batch_len++] = word;
        if (batch_len == kBatchCap) {
            return flush_batch();
        }
        return true;
    };

    auto stream_unordered = [&](bool preordered_flag) noexcept {
        if (preordered_flag) {
            summary.flags |= ChildTraceSummary::kTraceFlagPreordered;
        }
        summary.trace_time_us = now_us() - trace_start;
        if (!write_all(write_fd, &summary, sizeof(summary))) {
            return;
        }
        for (std::size_t i = 0; i < dead_count; ++i) {
            if (!emit_wire(dead_list[i], false)) {
                return;
            }
        }
        (void)flush_batch();
    };

    // Leaf fast path or ordered destruction disabled: zero extra mmap.
    if (!config_.ordered_destruction || dead_count <= 1 || !any_can_ref) {
        stream_unordered(true);
        munmap(scratch, scratch_bytes);
        close(write_fd);
        child_exit(0);
    }

    // Build CSR dead-to-dead graph ONLY over the dead_count dead objects (malloc-free).
    const std::size_t dead_entries_bytes = align_up_8(dead_count * sizeof(DeadSortEntry));
    const std::size_t offsets_bytes = align_up_8((dead_count + 1) * sizeof(std::uint32_t));
    const std::size_t s1_bytes = dead_entries_bytes + offsets_bytes;

    void* s1 = mmap(nullptr, s1_bytes, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (s1 == MAP_FAILED) {
        stream_unordered(false);
        munmap(scratch, scratch_bytes);
        close(write_fd);
        child_exit(0);
    }

    auto* s1_base = static_cast<std::byte*>(s1);
    auto* dead_entries = reinterpret_cast<DeadSortEntry*>(s1_base);
    auto* adj_offsets = reinterpret_cast<std::uint32_t*>(s1_base + dead_entries_bytes);

    std::uintptr_t dead_min = ~std::uintptr_t{0};
    std::uintptr_t dead_max = 0;
    for (std::size_t i = 0; i < dead_count; ++i) {
        AllocHeader* h = dead_list[i];
        const auto st = reinterpret_cast<std::uintptr_t>(h->payload);
        const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
        dead_entries[i] = DeadSortEntry{st, st + span, h};
        if (st < dead_min) dead_min = st;
        if (st + span > dead_max) dead_max = st + span;
    }
    dead_heapsort(dead_entries, dead_count);

    struct ChildEdgeCtx {
        const DeadSortEntry* entries;
        std::size_t count;
        std::uintptr_t min_addr;
        std::uintptr_t max_addr;
        std::uint32_t self_dead;
        std::uint32_t* targets;
        std::uint32_t cursor;
        bool count_only;
    };

    auto child_emit_edge = [](const void* ptr, void* raw_ctx) noexcept {
        if (ptr == nullptr) {
            return;
        }
        auto* ectx = static_cast<ChildEdgeCtx*>(raw_ctx);
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        if (addr < ectx->min_addr || addr >= ectx->max_addr) {
            return;
        }
        const std::size_t d_idx = dead_find_entry(ectx->entries, ectx->count, addr);
        if (d_idx == kNotFound || static_cast<std::uint32_t>(d_idx) == ectx->self_dead) {
            return;
        }
        if (!ectx->count_only) {
            ectx->targets[ectx->cursor] = static_cast<std::uint32_t>(d_idx);
        }
        ++ectx->cursor;
    };

    auto scan_dead_node_edges = [&](std::uint32_t du, ChildEdgeCtx& ectx) noexcept {
        const DeadSortEntry& entry = dead_entries[du];
        const AllocHeader* hdr = entry.hdr;
        const TypeDescriptor* desc = hdr->desc;
        if (desc != nullptr && !desc->conservative_scan) {
            const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
            for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                const void* target = nullptr;
                std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                child_emit_edge(target, &ectx);
            }
            for (std::size_t d_i = 0; d_i < desc->dyn_field_count; ++d_i) {
                desc->dyn_fields[d_i].scan(
                    obj_base + desc->dyn_fields[d_i].offset, child_emit_edge, &ectx);
            }
        } else {
            const std::uintptr_t a_start = (entry.start + sizeof(std::uintptr_t) - 1) &
                                           ~(sizeof(std::uintptr_t) - 1);
            const std::uintptr_t a_end = entry.end & ~(sizeof(std::uintptr_t) - 1);
            for (std::uintptr_t addr = a_start; addr + sizeof(std::uintptr_t) <= a_end;
                 addr += sizeof(std::uintptr_t)) {
                std::uintptr_t word = 0;
                std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                child_emit_edge(reinterpret_cast<const void*>(word), &ectx);
            }
        }
    };

    std::size_t total_edges = 0;
    for (std::uint32_t du = 0; du < static_cast<std::uint32_t>(dead_count); ++du) {
        adj_offsets[du] = static_cast<std::uint32_t>(total_edges);
        ChildEdgeCtx ectx{dead_entries, dead_count, dead_min, dead_max, du, nullptr, 0, true};
        scan_dead_node_edges(du, ectx);
        total_edges += ectx.cursor;
    }
    adj_offsets[dead_count] = static_cast<std::uint32_t>(total_edges);

    if (total_edges == 0) {
        munmap(s1, s1_bytes);
        stream_unordered(true);
        munmap(scratch, scratch_bytes);
        close(write_fd);
        child_exit(0);
    }

    struct ChildTarjanFrame {
        std::uint32_t u;
        std::uint32_t cursor;
    };

    const std::size_t targets_bytes = align_up_8(total_edges * sizeof(std::uint32_t));
    const std::size_t disc_bytes = align_up_8(dead_count * sizeof(std::uint32_t));
    const std::size_t low_bytes = align_up_8(dead_count * sizeof(std::uint32_t));
    const std::size_t on_stack_bytes = align_up_8(dead_count * sizeof(std::uint8_t));
    const std::size_t tstack_bytes = align_up_8(dead_count * sizeof(std::uint32_t));
    const std::size_t cstack_bytes = align_up_8(dead_count * sizeof(ChildTarjanFrame));
    const std::size_t scc_buf_bytes = align_up_8(dead_count * sizeof(std::uint32_t));
    const std::size_t s2_bytes = targets_bytes + disc_bytes + low_bytes + on_stack_bytes +
                                 tstack_bytes + cstack_bytes + scc_buf_bytes;

    void* s2 = mmap(nullptr, s2_bytes, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (s2 == MAP_FAILED) {
        munmap(s1, s1_bytes);
        stream_unordered(false);
        munmap(scratch, scratch_bytes);
        close(write_fd);
        child_exit(0);
    }

    std::byte* p2 = static_cast<std::byte*>(s2);
    auto* adj_targets = reinterpret_cast<std::uint32_t*>(p2); p2 += targets_bytes;
    auto* disc = reinterpret_cast<std::uint32_t*>(p2); p2 += disc_bytes;
    auto* low = reinterpret_cast<std::uint32_t*>(p2); p2 += low_bytes;
    auto* on_stack = reinterpret_cast<std::uint8_t*>(p2); p2 += on_stack_bytes;
    auto* tarjan_stack = reinterpret_cast<std::uint32_t*>(p2); p2 += tstack_bytes;
    auto* call_stack = reinterpret_cast<ChildTarjanFrame*>(p2); p2 += cstack_bytes;
    auto* scc_buf = reinterpret_cast<std::uint32_t*>(p2);

    for (std::uint32_t du = 0; du < static_cast<std::uint32_t>(dead_count); ++du) {
        ChildEdgeCtx ectx{dead_entries, dead_count, dead_min, dead_max, du, adj_targets, adj_offsets[du], false};
        scan_dead_node_edges(du, ectx);
    }

    summary.flags |= ChildTraceSummary::kTraceFlagPreordered;
    summary.trace_time_us = now_us() - trace_start;
    bool pipe_ok = write_all(write_fd, &summary, sizeof(summary));

    auto rev_less = [&](std::uint32_t da, std::uint32_t db) noexcept -> bool {
        const DeadSortEntry& ea = dead_entries[da];
        const DeadSortEntry& eb = dead_entries[db];
        if (ea.hdr->birth_cycle != eb.hdr->birth_cycle) {
            return ea.hdr->birth_cycle < eb.hdr->birth_cycle;
        }
        return ea.start > eb.start;
    };

    auto sort_scc_reverse = [&](std::uint32_t* arr, std::size_t n) noexcept {
        if (n < 2) {
            return;
        }
        auto sift = [&](std::size_t root, std::size_t end) noexcept {
            for (;;) {
                const std::size_t child = 2 * root + 1;
                if (child >= end) {
                    return;
                }
                std::size_t swap_i = root;
                if (rev_less(arr[swap_i], arr[child])) {
                    swap_i = child;
                }
                if (child + 1 < end && rev_less(arr[swap_i], arr[child + 1])) {
                    swap_i = child + 1;
                }
                if (swap_i == root) {
                    return;
                }
                const std::uint32_t tmp = arr[root];
                arr[root] = arr[swap_i];
                arr[swap_i] = tmp;
                root = swap_i;
            }
        };
        for (std::size_t i = n / 2; i > 0; --i) {
            sift(i - 1, n);
        }
        for (std::size_t end = n; end > 1; --end) {
            const std::uint32_t tmp = arr[0];
            arr[0] = arr[end - 1];
            arr[end - 1] = tmp;
            sift(0, end - 1);
        }
    };

    std::size_t t_top = 0;
    std::size_t c_top = 0;
    std::uint32_t next_disc = 1;

    for (std::uint32_t start_u = 0; pipe_ok && start_u < static_cast<std::uint32_t>(dead_count); ++start_u) {
        if (disc[start_u] != 0) {
            continue;
        }
        disc[start_u] = next_disc;
        low[start_u] = next_disc;
        ++next_disc;
        tarjan_stack[t_top++] = start_u;
        on_stack[start_u] = 1;
        call_stack[c_top++] = ChildTarjanFrame{start_u, adj_offsets[start_u]};

        while (c_top > 0) {
            ChildTarjanFrame& frame = call_stack[c_top - 1];
            const std::uint32_t u = frame.u;
            const std::uint32_t edge_end = adj_offsets[u + 1];

            if (frame.cursor < edge_end) {
                const std::uint32_t v = adj_targets[frame.cursor++];
                if (disc[v] == 0) {
                    disc[v] = next_disc;
                    low[v] = next_disc;
                    ++next_disc;
                    tarjan_stack[t_top++] = v;
                    on_stack[v] = 1;
                    call_stack[c_top++] = ChildTarjanFrame{v, adj_offsets[v]};
                } else if (on_stack[v] != 0 && disc[v] < low[u]) {
                    low[u] = disc[v];
                }
                continue;
            }

            if (low[u] == disc[u]) {
                std::size_t scc_len = 0;
                for (;;) {
                    const std::uint32_t w = tarjan_stack[--t_top];
                    on_stack[w] = 0;
                    scc_buf[scc_len++] = w;
                    if (w == u) {
                        break;
                    }
                }
                if (scc_len == 1) {
                    pipe_ok = emit_wire(dead_entries[scc_buf[0]].hdr, false);
                } else {
                    sort_scc_reverse(scc_buf, scc_len);
                    for (std::size_t k = 0; pipe_ok && k < scc_len; ++k) {
                        pipe_ok = emit_wire(dead_entries[scc_buf[k]].hdr, k > 0);
                    }
                }
                if (!pipe_ok) {
                    break;
                }
            }

            const std::uint32_t finished_low = low[u];
            --c_top;
            if (c_top > 0) {
                const std::uint32_t parent = call_stack[c_top - 1].u;
                if (finished_low < low[parent]) {
                    low[parent] = finished_low;
                }
            }
        }
    }

    if (pipe_ok) {
        (void)flush_batch();
    }

    munmap(s2, s2_bytes);
    munmap(s1, s1_bytes);
    munmap(scratch, scratch_bytes);
    close(write_fd);
    child_exit(0);
}

CollectionStats Collector::finish_cycle_from_pipe(const ForkCycle& cycle) noexcept {
    CollectionStats stats{};
    stats.cycle_id = cycle.cycle_id;
    stats.is_minor_gc = cycle.is_minor;
    stats.child_pid = cycle.pid;
    stats.suspend_us = cycle.suspend_us;
    stats.fork_us = cycle.fork_us;
    stats.stw_pause_us = cycle.stw_pause_us;
    stats.threads_snapshotted = cycle.threads_snapshotted;
    stats.adopted_objects = cycle.adopted_objects;

    ChildTraceSummary summary{};
    const bool got_summary = read_exact(cycle.read_fd, &summary, sizeof(summary)) &&
                             summary.magic == ChildTraceSummary::kMagic;
    const bool preordered =
        got_summary && ((summary.flags & ChildTraceSummary::kTraceFlagPreordered) != 0);
    if (got_summary) {
        stats.trace_time_us = summary.trace_time_us;
        if ((summary.flags & ChildTraceSummary::kTraceFlagMinor) != 0) {
            stats.is_minor_gc = true;
        }
        apply_gen_stats(stats, summary.gen);
    }

    auto enqueue_dead_word = [&](std::uintptr_t raw) noexcept {
        const bool cycle_cont = (raw & kWireCycleContinueBit) != 0;
        auto* hdr = reinterpret_cast<AllocHeader*>(raw & ~kWireCycleContinueBit);
        if (hdr != nullptr && hdr->magic == AllocHeader::kMagic) {
            std::uint8_t expected = static_cast<std::uint8_t>(AllocState::Active);
            if (hdr->state.compare_exchange_strong(
                    expected,
                    static_cast<std::uint8_t>(AllocState::PendingDelete),
                    std::memory_order_acq_rel,
                    std::memory_order_relaxed)) {
                hdr->reserved_flags = static_cast<std::uint16_t>(
                    AllocHeader::kFlagTracked |
                    (preordered ? AllocHeader::kFlagPreordered : 0u) |
                    (cycle_cont ? AllocHeader::kFlagCycleContinue : 0u));
                stats.collected_objects += 1;
                stats.bytes_reclaimed += hdr->block_size;
                pending_delete_count_.fetch_add(1, std::memory_order_release);
                pending_deletes_.push(hdr);
            }
        }
    };

    std::uintptr_t dead_buf[256];
    std::byte partial_buf[sizeof(std::uintptr_t)];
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
                const std::size_t need = sizeof(std::uintptr_t) - partial_len;
                const std::size_t take = avail < need ? avail : need;
                std::memcpy(partial_buf + partial_len, bytes, take);
                partial_len += take;
                offset += take;
                if (partial_len == sizeof(std::uintptr_t)) {
                    std::uintptr_t raw = 0;
                    std::memcpy(&raw, partial_buf, sizeof(raw));
                    partial_len = 0;
                    enqueue_dead_word(raw);
                }
            }

            const std::size_t remaining = avail - offset;
            const std::size_t full_ptrs = remaining / sizeof(std::uintptr_t);
            for (std::size_t i = 0; i < full_ptrs; ++i) {
                std::uintptr_t raw = 0;
                std::memcpy(&raw, bytes + offset + i * sizeof(std::uintptr_t), sizeof(raw));
                enqueue_dead_word(raw);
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

    if (!stats.is_minor_gc) {
        update_pacing_after_cycle(stats.heap_after_bytes, now_us());
    } else {
        last_gc_end_us_.store(now_us(), std::memory_order_relaxed);
        last_gc_total_alloc_bytes_.store(allocator_.total_bytes_allocated(),
                                         std::memory_order_relaxed);
        refresh_pacing_target();
    }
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

WinSnapshot* capture_win_snapshot(AllocHeader* old_track_head,
                                  AllocHeader* young_track_head,
                                  AllocHeader* const* adopted_shards,
                                  std::size_t shard_count,
                                  const SnapshotSession& session,
                                  const MemoryRange* global_ranges,
                                  std::size_t global_range_count,
                                  bool scan_globals,
                                  const detail::RootChunk* root_chunks_head,
                                  std::uint64_t start_us,
                                  std::uint64_t stw_start_us) noexcept {
    std::size_t total = 0;
    for (AllocHeader* h = old_track_head; h != nullptr; h = h->track_next) {
        if (is_active_header(h)) {
            ++total;
        }
    }
    for (AllocHeader* h = young_track_head; h != nullptr; h = h->track_next) {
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

    for (AllocHeader* h = old_track_head; h != nullptr; h = h->track_next) {
        record(h);
    }
    for (AllocHeader* h = young_track_head; h != nullptr; h = h->track_next) {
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
    for (const detail::RootChunk* chunk = root_chunks_head; chunk != nullptr; chunk = chunk->next) {
        const std::size_t raw_used = chunk->used.load(std::memory_order_acquire);
        const std::size_t limit = raw_used < detail::RootChunk::kSlots
                                      ? raw_used
                                      : detail::RootChunk::kSlots;
        for (std::size_t i = 0; i < limit; ++i) {
            void** slot = chunk->slots[i].slot_ptr.load(std::memory_order_acquire);
            if (slot != nullptr) {
                void* val = nullptr;
                std::memcpy(&val, slot, sizeof(val));
                win_emit_ptr(val, &root_ctx);
            }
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

void push_dead_ordered_win(const WinTraceEntry* entries,
                           std::size_t count,
                           const std::uint8_t* marked,
                           bool ordered_destruction,
                           TreiberStack<AllocHeader, &AllocHeader::delete_next>& pending_deletes,
                           std::atomic<std::size_t>& pending_delete_count,
                           CollectionStats& stats,
                           const VmVec<std::uintptr_t>* snap_edges = nullptr) noexcept {
    auto push_one = [&](AllocHeader* hdr, bool preordered, bool cycle_cont) noexcept {
        std::uint8_t exp = static_cast<std::uint8_t>(AllocState::Active);
        if (hdr->state.compare_exchange_strong(
                exp, static_cast<std::uint8_t>(AllocState::PendingDelete),
                std::memory_order_acq_rel, std::memory_order_relaxed)) {
            hdr->reserved_flags = static_cast<std::uint16_t>(
                (preordered ? AllocHeader::kFlagPreordered : 0u) |
                (cycle_cont ? AllocHeader::kFlagCycleContinue : 0u));
            stats.collected_objects += 1;
            stats.bytes_reclaimed += hdr->block_size;
            pending_delete_count.fetch_add(1, std::memory_order_release);
            pending_deletes.push(hdr);
        }
    };

    auto push_unordered = [&](bool preordered_flag) noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            if (marked[i] == 0) {
                push_one(entries[i].hdr, preordered_flag, false);
            }
        }
    };

    std::size_t dead_count = 0;
    bool any_can_ref = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (marked[i] == 0) {
            ++dead_count;
            if (ordered_destruction && !any_can_ref) {
                if (snap_edges != nullptr) {
                    if (entries[i].edge_count > 0) {
                        any_can_ref = true;
                    }
                } else {
                    const TypeDescriptor* desc = entries[i].hdr->desc;
                    if (desc == nullptr || desc->conservative_scan ||
                        desc->ptr_offset_count > 0 || desc->dyn_field_count > 0) {
                        any_can_ref = true;
                    }
                }
            }
        }
    }

    if (!ordered_destruction || dead_count <= 1 || !any_can_ref) {
        push_unordered(true);
        return;
    }

    try {
        constexpr std::uint32_t kDeadNone = ~std::uint32_t{0};
        std::vector<std::uint32_t> dead_idx_of(count, kDeadNone);
        std::vector<std::uint32_t> dead_to_entry;
        dead_to_entry.reserve(dead_count);
        for (std::size_t i = 0; i < count; ++i) {
            if (marked[i] == 0) {
                dead_idx_of[i] = static_cast<std::uint32_t>(dead_to_entry.size());
                dead_to_entry.push_back(static_cast<std::uint32_t>(i));
            }
        }

        std::vector<std::uint32_t> adj_offsets(dead_count + 1, 0);
        std::vector<std::uint32_t> adj_targets;
        adj_targets.reserve(dead_count);

        struct DeadEdgeCtx {
            const WinTraceEntry* entries;
            std::size_t count;
            const std::uint32_t* dead_idx_of;
            std::uint32_t self_du;
            std::vector<std::uint32_t>* targets;
            std::uintptr_t min_addr;
            std::uintptr_t max_addr;
        };

        std::uintptr_t min_addr = entries[0].start;
        std::uintptr_t max_addr = entries[count - 1].end;
        for (std::size_t i = 0; i < count; ++i) {
            if (entries[i].end > max_addr) {
                max_addr = entries[i].end;
            }
        }

        auto emit_dead_edge = [](const void* ptr, void* raw_ctx) noexcept {
            if (ptr == nullptr) {
                return;
            }
            auto* ctx = static_cast<DeadEdgeCtx*>(raw_ctx);
            const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
            if (addr < ctx->min_addr || addr >= ctx->max_addr) {
                return;
            }
            const std::size_t target_entry = win_find_entry(ctx->entries, ctx->count, addr);
            if (target_entry != kNotFound) {
                const std::uint32_t dv = ctx->dead_idx_of[target_entry];
                if (dv != kDeadNone && dv != ctx->self_du) {
                    ctx->targets->push_back(dv);
                }
            }
        };

        for (std::size_t du = 0; du < dead_count; ++du) {
            adj_offsets[du] = static_cast<std::uint32_t>(adj_targets.size());
            const WinTraceEntry& e = entries[dead_to_entry[du]];
            if (snap_edges != nullptr) {
                for (std::size_t k = 0; k < e.edge_count; ++k) {
                    const std::size_t target_entry =
                        win_find_entry(entries, count, snap_edges->data[e.edge_begin + k]);
                    if (target_entry != kNotFound) {
                        const std::uint32_t dv = dead_idx_of[target_entry];
                        if (dv != kDeadNone && dv != static_cast<std::uint32_t>(du)) {
                            adj_targets.push_back(dv);
                        }
                    }
                }
            } else {
                // Dead objects are unreachable; reading their fields off-STW is race-free.
                DeadEdgeCtx ectx{entries, count, dead_idx_of.data(),
                                 static_cast<std::uint32_t>(du), &adj_targets,
                                 min_addr, max_addr};
                const AllocHeader* hdr = e.hdr;
                const TypeDescriptor* desc = hdr->desc;
                if (desc != nullptr && !desc->conservative_scan) {
                    const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                    for (std::size_t p = 0; p < desc->ptr_offset_count; ++p) {
                        const void* target = nullptr;
                        std::memcpy(&target, obj_base + desc->ptr_offsets[p], sizeof(target));
                        emit_dead_edge(target, &ectx);
                    }
                    for (std::size_t d = 0; d < desc->dyn_field_count; ++d) {
                        desc->dyn_fields[d].scan(
                            obj_base + desc->dyn_fields[d].offset, emit_dead_edge, &ectx);
                    }
                } else {
                    const std::uintptr_t a_start = align_up_8(e.start);
                    for (std::uintptr_t addr = a_start; addr + sizeof(std::uintptr_t) <= e.end;
                         addr += sizeof(std::uintptr_t)) {
                        std::uintptr_t word = 0;
                        std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                        emit_dead_edge(reinterpret_cast<const void*>(word), &ectx);
                    }
                }
            }
        }
        adj_offsets[dead_count] = static_cast<std::uint32_t>(adj_targets.size());

        if (adj_targets.empty()) {
            push_unordered(true);
            return;
        }

        struct Frame {
            std::uint32_t u;
            std::uint32_t cursor;
        };
        std::vector<std::uint32_t> disc(dead_count, 0);
        std::vector<std::uint32_t> low(dead_count, 0);
        std::vector<std::uint8_t> on_stack(dead_count, 0);
        std::vector<std::uint32_t> tstack;
        std::vector<Frame> cstack;
        std::vector<std::uint32_t> scc;
        tstack.reserve(dead_count);
        cstack.reserve(dead_count);
        scc.reserve(dead_count);

        std::uint32_t next_disc = 1;
        for (std::uint32_t start_u = 0; start_u < static_cast<std::uint32_t>(dead_count); ++start_u) {
            if (disc[start_u] != 0) {
                continue;
            }
            disc[start_u] = next_disc;
            low[start_u] = next_disc;
            ++next_disc;
            tstack.push_back(start_u);
            on_stack[start_u] = 1;
            cstack.push_back(Frame{start_u, adj_offsets[start_u]});

            while (!cstack.empty()) {
                Frame& f = cstack.back();
                const std::uint32_t u = f.u;
                const std::uint32_t end = adj_offsets[u + 1];
                if (f.cursor < end) {
                    const std::uint32_t v = adj_targets[f.cursor++];
                    if (disc[v] == 0) {
                        disc[v] = next_disc;
                        low[v] = next_disc;
                        ++next_disc;
                        tstack.push_back(v);
                        on_stack[v] = 1;
                        cstack.push_back(Frame{v, adj_offsets[v]});
                    } else if (on_stack[v] != 0 && disc[v] < low[u]) {
                        low[u] = disc[v];
                    }
                    continue;
                }
                if (low[u] == disc[u]) {
                    scc.clear();
                    for (;;) {
                        const std::uint32_t w = tstack.back();
                        tstack.pop_back();
                        on_stack[w] = 0;
                        scc.push_back(w);
                        if (w == u) {
                            break;
                        }
                    }
                    if (scc.size() == 1) {
                        push_one(entries[dead_to_entry[scc[0]]].hdr, true, false);
                    } else {
                        std::sort(scc.begin(), scc.end(),
                                  [&](std::uint32_t da, std::uint32_t db) noexcept {
                                      const WinTraceEntry& ea = entries[dead_to_entry[da]];
                                      const WinTraceEntry& eb = entries[dead_to_entry[db]];
                                      if (ea.hdr->birth_cycle != eb.hdr->birth_cycle) {
                                          return ea.hdr->birth_cycle < eb.hdr->birth_cycle;
                                      }
                                      return ea.start > eb.start;
                                  });
                        for (std::size_t k = 0; k < scc.size(); ++k) {
                            push_one(entries[dead_to_entry[scc[k]]].hdr, true, k > 0);
                        }
                    }
                }
                const std::uint32_t finished_low = low[u];
                cstack.pop_back();
                if (!cstack.empty()) {
                    const std::uint32_t p = cstack.back().u;
                    if (finished_low < low[p]) {
                        low[p] = finished_low;
                    }
                }
            }
        }
    } catch (...) {
        push_unordered(false);
    }
}

void push_dead_list_ordered_win(AllocHeader* const* dead_list,
                                std::size_t dead_count,
                                bool ordered_destruction,
                                TreiberStack<AllocHeader, &AllocHeader::delete_next>& pending_deletes,
                                std::atomic<std::size_t>& pending_delete_count,
                                CollectionStats& stats) noexcept {
    auto push_one = [&](AllocHeader* hdr, bool preordered, bool cycle_cont) noexcept {
        std::uint8_t exp = static_cast<std::uint8_t>(AllocState::Active);
        if (hdr->state.compare_exchange_strong(
                exp, static_cast<std::uint8_t>(AllocState::PendingDelete),
                std::memory_order_acq_rel, std::memory_order_relaxed)) {
            hdr->reserved_flags = static_cast<std::uint16_t>(
                AllocHeader::kFlagTracked |
                (preordered ? AllocHeader::kFlagPreordered : 0u) |
                (cycle_cont ? AllocHeader::kFlagCycleContinue : 0u));
            stats.collected_objects += 1;
            stats.bytes_reclaimed += hdr->block_size;
            pending_delete_count.fetch_add(1, std::memory_order_release);
            pending_deletes.push(hdr);
        }
    };

    auto push_unordered = [&](bool preordered_flag) noexcept {
        for (std::size_t i = 0; i < dead_count; ++i) {
            push_one(dead_list[i], preordered_flag, false);
        }
    };

    if (dead_count == 0) {
        return;
    }
    bool any_can_ref = false;
    if (ordered_destruction && dead_count > 1) {
        for (std::size_t i = 0; i < dead_count; ++i) {
            const TypeDescriptor* desc = dead_list[i]->desc;
            if (desc == nullptr || desc->conservative_scan || !desc->is_leaf) {
                any_can_ref = true;
                break;
            }
        }
    }
    if (!ordered_destruction || dead_count <= 1 || !any_can_ref) {
        push_unordered(true);
        return;
    }

    try {
        std::vector<DeadSortEntry> entries;
        entries.reserve(dead_count);
        std::uintptr_t min_addr = ~std::uintptr_t{0};
        std::uintptr_t max_addr = 0;
        for (std::size_t i = 0; i < dead_count; ++i) {
            AllocHeader* h = dead_list[i];
            const auto st = reinterpret_cast<std::uintptr_t>(h->payload);
            const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
            entries.push_back(DeadSortEntry{st, st + span, h});
            if (st < min_addr) min_addr = st;
            if (st + span > max_addr) max_addr = st + span;
        }
        dead_heapsort(entries.data(), dead_count);

        std::vector<std::uint32_t> adj_offsets(dead_count + 1, 0);
        std::vector<std::uint32_t> adj_targets;
        adj_targets.reserve(dead_count);

        struct DeadCtx {
            const DeadSortEntry* entries;
            std::size_t count;
            std::uintptr_t min_addr;
            std::uintptr_t max_addr;
            std::uint32_t self_du;
            std::vector<std::uint32_t>* targets;
        };
        auto emit_e = [](const void* ptr, void* raw_ctx) noexcept {
            if (ptr == nullptr) {
                return;
            }
            auto* ctx = static_cast<DeadCtx*>(raw_ctx);
            const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
            if (addr < ctx->min_addr || addr >= ctx->max_addr) {
                return;
            }
            const std::size_t d_idx = dead_find_entry(ctx->entries, ctx->count, addr);
            if (d_idx != kNotFound && static_cast<std::uint32_t>(d_idx) != ctx->self_du) {
                ctx->targets->push_back(static_cast<std::uint32_t>(d_idx));
            }
        };

        for (std::size_t du = 0; du < dead_count; ++du) {
            adj_offsets[du] = static_cast<std::uint32_t>(adj_targets.size());
            const DeadSortEntry& e = entries[du];
            const AllocHeader* hdr = e.hdr;
            const TypeDescriptor* desc = hdr->desc;
            DeadCtx dctx{entries.data(), dead_count, min_addr, max_addr,
                         static_cast<std::uint32_t>(du), &adj_targets};
            if (desc != nullptr && !desc->conservative_scan) {
                const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                    const void* target = nullptr;
                    std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                    emit_e(target, &dctx);
                }
                for (std::size_t d_i = 0; d_i < desc->dyn_field_count; ++d_i) {
                    desc->dyn_fields[d_i].scan(
                        obj_base + desc->dyn_fields[d_i].offset, emit_e, &dctx);
                }
            } else {
                const std::uintptr_t a_start = align_up_8(e.start);
                for (std::uintptr_t addr = a_start; addr + sizeof(std::uintptr_t) <= e.end;
                     addr += sizeof(std::uintptr_t)) {
                    std::uintptr_t word = 0;
                    std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                    emit_e(reinterpret_cast<const void*>(word), &dctx);
                }
            }
        }
        adj_offsets[dead_count] = static_cast<std::uint32_t>(adj_targets.size());

        if (adj_targets.empty()) {
            push_unordered(true);
            return;
        }

        struct Frame {
            std::uint32_t u;
            std::uint32_t cursor;
        };
        std::vector<std::uint32_t> disc(dead_count, 0);
        std::vector<std::uint32_t> low(dead_count, 0);
        std::vector<std::uint8_t> on_stack(dead_count, 0);
        std::vector<std::uint32_t> tstack;
        std::vector<Frame> cstack;
        std::vector<std::uint32_t> scc;
        tstack.reserve(dead_count);
        cstack.reserve(dead_count);
        scc.reserve(dead_count);

        std::uint32_t next_disc = 1;
        for (std::uint32_t start_u = 0; start_u < static_cast<std::uint32_t>(dead_count); ++start_u) {
            if (disc[start_u] != 0) {
                continue;
            }
            disc[start_u] = next_disc;
            low[start_u] = next_disc;
            ++next_disc;
            tstack.push_back(start_u);
            on_stack[start_u] = 1;
            cstack.push_back(Frame{start_u, adj_offsets[start_u]});

            while (!cstack.empty()) {
                Frame& f = cstack.back();
                const std::uint32_t u = f.u;
                const std::uint32_t end = adj_offsets[u + 1];
                if (f.cursor < end) {
                    const std::uint32_t v = adj_targets[f.cursor++];
                    if (disc[v] == 0) {
                        disc[v] = next_disc;
                        low[v] = next_disc;
                        ++next_disc;
                        tstack.push_back(v);
                        on_stack[v] = 1;
                        cstack.push_back(Frame{v, adj_offsets[v]});
                    } else if (on_stack[v] != 0 && disc[v] < low[u]) {
                        low[u] = disc[v];
                    }
                    continue;
                }
                if (low[u] == disc[u]) {
                    scc.clear();
                    for (;;) {
                        const std::uint32_t w = tstack.back();
                        tstack.pop_back();
                        on_stack[w] = 0;
                        scc.push_back(w);
                        if (w == u) {
                            break;
                        }
                    }
                    if (scc.size() == 1) {
                        push_one(entries[scc[0]].hdr, true, false);
                    } else {
                        std::sort(scc.begin(), scc.end(),
                                  [&](std::uint32_t da, std::uint32_t db) noexcept {
                                      const DeadSortEntry& ea = entries[da];
                                      const DeadSortEntry& eb = entries[db];
                                      if (ea.hdr->birth_cycle != eb.hdr->birth_cycle) {
                                          return ea.hdr->birth_cycle < eb.hdr->birth_cycle;
                                      }
                                      return ea.start > eb.start;
                                  });
                        for (std::size_t k = 0; k < scc.size(); ++k) {
                            push_one(entries[scc[k]].hdr, true, k > 0);
                        }
                    }
                }
                const std::uint32_t finished_low = low[u];
                cstack.pop_back();
                if (!cstack.empty()) {
                    const std::uint32_t p = cstack.back().u;
                    if (finished_low < low[p]) {
                        low[p] = finished_low;
                    }
                }
            }
        }
    } catch (...) {
        push_unordered(false);
    }
}

}  // namespace

void Collector::win_track_special_locked(AllocHeader* hdr) noexcept {
    if (hdr == nullptr) {
        return;
    }
    const TypeDescriptor* desc = hdr->desc;
    if (desc != nullptr && !desc->conservative_scan && desc->dyn_field_count > 0) {
        try {
            if (win_dyn_idx_.find(hdr) == win_dyn_idx_.end()) {
                win_dyn_idx_.emplace(hdr, win_dyn_objs_.size());
                win_dyn_objs_.push_back(hdr);
            }
        } catch (...) {
            win_tracking_degraded_ = true;
        }
    }
    if (hdr->size_class == SlabAllocator::kLargeWriteWatchClass) {
        try {
            if (win_large_ww_idx_.find(hdr) == win_large_ww_idx_.end()) {
                win_large_ww_idx_.emplace(hdr, win_large_ww_objs_.size());
                win_large_ww_objs_.push_back(hdr);
            }
        } catch (...) {
            win_tracking_degraded_ = true;
        }
    } else if (hdr->size_class == SlabAllocator::kLargeClass && !win_is_leaf_descriptor(desc)) {
        ++win_non_ww_large_count_;
    }
}

void Collector::win_untrack_special_locked(AllocHeader* hdr) noexcept {
    if (hdr == nullptr) {
        return;
    }
    if (auto it = win_dyn_idx_.find(hdr); it != win_dyn_idx_.end()) {
        const std::size_t idx = it->second;
        const std::size_t last = win_dyn_objs_.size() - 1;
        if (idx != last) {
            AllocHeader* moved = win_dyn_objs_[last];
            win_dyn_objs_[idx] = moved;
            win_dyn_idx_[moved] = idx;
        }
        win_dyn_objs_.pop_back();
        win_dyn_idx_.erase(it);
    }
    if (auto it = win_large_ww_idx_.find(hdr); it != win_large_ww_idx_.end()) {
        const std::size_t idx = it->second;
        const std::size_t last = win_large_ww_objs_.size() - 1;
        if (idx != last) {
            AllocHeader* moved = win_large_ww_objs_[last];
            win_large_ww_objs_[idx] = moved;
            win_large_ww_idx_[moved] = idx;
        }
        win_large_ww_objs_.pop_back();
        win_large_ww_idx_.erase(it);
    } else if (hdr->size_class == SlabAllocator::kLargeClass &&
               !win_is_leaf_descriptor(hdr->desc) &&
               win_non_ww_large_count_ > 0) {
        --win_non_ww_large_count_;
    }
}

void Collector::win_clear_special_locked() noexcept {
    win_dyn_objs_.clear();
    win_dyn_idx_.clear();
    win_large_ww_objs_.clear();
    win_large_ww_idx_.clear();
    win_non_ww_large_count_ = 0;
    win_tracking_degraded_ = false;
}

void* Collector::start_win_cycle(bool is_async,
                                 GcTriggerCause cause,
                                 bool is_minor,
                                 std::uintptr_t self_sp_floor,
                                 std::uint64_t start_us) noexcept {
    (void)is_async;
    std::lock_guard<std::mutex> track_lock(track_mutex_);

    const std::uint32_t old_cutoff = old_gen_cutoff_cycle_;
    const bool effective_minor = is_minor && (old_cutoff > 0);

    // Pre-drain intake shards BEFORE suspending peers (keeps STW #1 O(threads)).
    std::size_t pre_adopted = 0;
    for (int pass = 0; pass < 2; ++pass) {
        std::size_t drained = 0;
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            AllocHeader* shard = intake_shards_[i].stack.take_all();
            if (shard != nullptr) {
                drained += splice_adopted_locked(shard);
            }
        }
        pre_adopted += drained;
        if (drained == 0) {
            break;
        }
    }

    if (win_tracking_degraded_ || win_non_ww_large_count_ > 0) {
        return nullptr;
    }
    const SlabChunk* chunks_head = allocator_.slab_chunks_head();
    for (const SlabChunk* c = chunks_head; c != nullptr; c = c->next) {
        if (!c->is_leaf_slab && !c->write_watch) {
            return nullptr;
        }
    }

    auto* state = static_cast<WinCycleState*>(
        VirtualAlloc(nullptr, sizeof(WinCycleState), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (state == nullptr) {
        return nullptr;
    }
    new (state) WinCycleState{};
    state->start_us = start_us;
    state->cause = cause;
    state->tenuring_threshold = logger_.tenuring_threshold();
    state->is_minor = effective_minor;
    state->old_cutoff = old_cutoff;

    const std::size_t roots_hint = std::max<std::size_t>(2048, win_prev_roots_cap_);
    const std::size_t dyn_edges_hint =
        std::max<std::size_t>(win_dyn_objs_.size() * 4 + 64, win_prev_dyn_edges_cap_);
    if (!state->roots.reserve(roots_hint) ||
        !state->dyn_snaps.reserve(win_dyn_objs_.size() + 32) ||
        !state->dyn_edges.reserve(dyn_edges_hint) ||
        !state->ww_regions.reserve(win_large_ww_objs_.size() + 32)) {
        state->release();
        return nullptr;
    }

    // STW #1: O(threads) root snapshot + dynamic-container snapshot + ResetWriteWatch.
    const std::uint64_t stw1_start = now_us();
    prepare_and_suspend(snapshot_session_, self_sp_floor);
    const std::uint64_t suspend1_done = now_us();
    state->suspend1_us = suspend1_done - stw1_start;
    state->threads_snapshotted = snapshot_session_.count;
    state->peer_count_stw1 = snapshot_session_.handle_count;

    AllocHeader* adopted_shards[kNumIntakeShards]{};
    for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
        adopted_shards[i] = intake_shards_[i].stack.take_all();
    }

    const std::uint64_t cid = cycle_counter_.fetch_add(1, std::memory_order_acq_rel);
    state->cycle_id = cid;
    alloc_cycle_.store(static_cast<std::uint32_t>(cid + 1), std::memory_order_relaxed);

    const std::uintptr_t min_vm = allocator_.min_vm_addr();
    const std::uintptr_t max_vm = allocator_.max_vm_addr();
    state->stw1_min_vm = min_vm;
    state->stw1_max_vm = max_vm;

    bool ww_ok = true;
    for (std::size_t i = 0; i < kNumIntakeShards && ww_ok; ++i) {
        for (AllocHeader* h = adopted_shards[i]; h != nullptr; h = h->intake_next) {
            if (is_active_header(h) &&
                h->size_class == SlabAllocator::kLargeClass &&
                !win_is_leaf_descriptor(h->desc)) {
                ww_ok = false;
                break;
            }
        }
    }

    if (ww_ok && max_vm > min_vm) {
        WinEmitCtx root_ctx{&state->roots, min_vm, max_vm, true};
        for (const detail::RootChunk* chunk = root_chunks_head_.load(std::memory_order_acquire);
             chunk != nullptr; chunk = chunk->next) {
            const std::size_t raw_used = chunk->used.load(std::memory_order_acquire);
            const std::size_t limit = raw_used < detail::RootChunk::kSlots
                                          ? raw_used
                                          : detail::RootChunk::kSlots;
            for (std::size_t i = 0; i < limit; ++i) {
                void** slot = chunk->slots[i].slot_ptr.load(std::memory_order_acquire);
                if (slot != nullptr) {
                    void* val = nullptr;
                    std::memcpy(&val, slot, sizeof(val));
                    win_emit_ptr(val, &root_ctx);
                }
            }
        }
        for (std::size_t i = 0; i < snapshot_session_.count; ++i) {
            const ThreadSnapshot& ts = snapshot_session_.snapshots[i];
            if (!ts.valid) {
                continue;
            }
            for (std::size_t r = 0; r < ts.reg_count; ++r) {
                const auto word = static_cast<std::uintptr_t>(ts.regs[r]);
                if (word >= min_vm && word < max_vm) {
                    if (!state->roots.push(word)) {
                        root_ctx.ok = false;
                        break;
                    }
                }
            }
            if (root_ctx.ok && ts.stack_hi > ts.stack_lo) {
                win_scan_range(root_ctx, ts.stack_lo, ts.stack_hi);
            }
        }
        if (config_.scan_globals && root_ctx.ok) {
            for (std::size_t g = 0; g < global_range_count_; ++g) {
                win_scan_range(root_ctx, global_ranges_[g].start, global_ranges_[g].end);
            }
        }

        WinEmitCtx dyn_ctx{&state->dyn_edges, min_vm, max_vm, root_ctx.ok};
        auto snap_dyn = [&](AllocHeader* h) noexcept {
            if (!dyn_ctx.ok || !is_active_header(h)) {
                return;
            }
            const TypeDescriptor* desc = h->desc;
            if (desc == nullptr || desc->conservative_scan || desc->dyn_field_count == 0) {
                return;
            }
            const std::size_t begin = state->dyn_edges.size;
            const auto* obj_base = static_cast<const std::byte*>(h->payload);
            for (std::size_t d = 0; d < desc->dyn_field_count; ++d) {
                desc->dyn_fields[d].scan(
                    obj_base + desc->dyn_fields[d].offset, &win_emit_ptr, &dyn_ctx);
            }
            if (!state->dyn_snaps.push(WinDynSnap{h, begin, state->dyn_edges.size - begin, kNotFound})) {
                dyn_ctx.ok = false;
            }
        };
        for (AllocHeader* h : win_dyn_objs_) {
            snap_dyn(h);
        }
        for (std::size_t s = 0; s < kNumIntakeShards; ++s) {
            for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
                snap_dyn(h);
            }
        }

        state->chunks_head = allocator_.slab_chunks_head();
        for (const SlabChunk* c = state->chunks_head; c != nullptr; c = c->next) {
            if (c->is_leaf_slab) {
                continue;
            }
            if (!c->write_watch) {
                ww_ok = false;
                break;
            }
            ResetWriteWatch(const_cast<SlabChunk*>(c), c->size);
        }
        auto record_ww_obj = [&](AllocHeader* h) noexcept {
            if (!ww_ok || !is_active_header(h) || h->size_class != SlabAllocator::kLargeWriteWatchClass) {
                return;
            }
            if (!state->ww_regions.push(WinWatchRegion{h, h->block_size})) {
                ww_ok = false;
                return;
            }
            ResetWriteWatch(h, h->block_size);
        };
        for (AllocHeader* h : win_large_ww_objs_) {
            record_ww_obj(h);
        }
        for (std::size_t s = 0; s < kNumIntakeShards; ++s) {
            for (AllocHeader* h = adopted_shards[s]; h != nullptr; h = h->intake_next) {
                record_ww_obj(h);
            }
        }

        // Clear sticky card table on Major GC right before resuming mutators.
        if (ww_ok && !effective_minor) {
            clear_card_table();
        }

        ww_ok = ww_ok && root_ctx.ok && dyn_ctx.ok;
    } else if (ww_ok && !effective_minor) {
        clear_card_table();
    }

    resume_and_cleanup(snapshot_session_);
    const std::uint64_t resume1_done = now_us();
    state->stw1_pause_us = resume1_done - stw1_start;
    state->snap1_us = resume1_done - suspend1_done;

    constexpr std::size_t kMaxHintCap = 4u * 1024u * 1024u;
    win_prev_roots_cap_ = std::min<std::size_t>(
        kMaxHintCap, std::max<std::size_t>(2048, state->roots.size + state->roots.size / 4));
    win_prev_dyn_edges_cap_ = std::min<std::size_t>(
        kMaxHintCap, std::max<std::size_t>(256, state->dyn_edges.size + state->dyn_edges.size / 4));

    std::size_t post_adopted = 0;
    for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
        post_adopted += splice_adopted_locked(adopted_shards[i]);
    }
    state->adopted_objects = pre_adopted + post_adopted;

    if (!ww_ok) {
        state->release();
        return nullptr;
    }

    // Snapshot tiny large-object table (and Young/unbarriered-Old lists for Minor GC)
    // off-STW while still holding track_mutex_ before mutators can unlink them.
    if (!large_objs_.empty()) {
        if (state->large_entries.reserve(large_objs_.size())) {
            for (AllocHeader* h : large_objs_) {
                if (is_active_header(h) && h->birth_cycle <= static_cast<std::uint32_t>(cid)) {
                    const auto st = reinterpret_cast<std::uintptr_t>(h->payload);
                    const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
                    state->large_entries.data[state->large_entries.size++] =
                        BiBopLargeEntry{st, st + span, h};
                }
            }
        }
    }

    if (effective_minor) {
        std::size_t y_cnt = 0;
        for (AllocHeader* h = young_track_head_; h != nullptr; h = h->track_next) {
            if (is_active_header(h) && h->birth_cycle >= old_cutoff &&
                h->birth_cycle <= static_cast<std::uint32_t>(cid)) {
                ++y_cnt;
            }
        }
        if (y_cnt > 0 && state->young_objs.reserve(y_cnt)) {
            for (AllocHeader* h = young_track_head_; h != nullptr; h = h->track_next) {
                if (is_active_header(h) && h->birth_cycle >= old_cutoff &&
                    h->birth_cycle <= static_cast<std::uint32_t>(cid)) {
                    state->young_objs.data[state->young_objs.size++] = h;
                }
            }
        }
        if (!unbarriered_objs_.empty() && state->unbarriered_old.reserve(unbarriered_objs_.size())) {
            for (AllocHeader* h : unbarriered_objs_) {
                if (is_active_header(h) && h->birth_cycle < old_cutoff) {
                    state->unbarriered_old.data[state->unbarriered_old.size++] = h;
                }
            }
        }
        ++minor_cycles_since_major_;
    } else {
        promote_young_to_old_locked(static_cast<std::uint32_t>(cid + 1));
    }

    return state;
}

CollectionStats Collector::run_win_concurrent_cycle(void* raw_state,
                                                    bool is_async,
                                                    std::uintptr_t self_sp_floor) noexcept {
    auto* state = static_cast<WinCycleState*>(raw_state);
    const std::uint64_t trace_start = now_us();

    CollectionStats stats{};
    stats.cycle_id = state->cycle_id;
    stats.is_minor_gc = state->is_minor;
    stats.trigger_cause = state->cause;
    stats.pressure_level = effective_pressure_level();
    stats.child_pid = current_process_id();
    stats.threads_snapshotted = state->threads_snapshotted;
    stats.adopted_objects = state->adopted_objects;

    std::uint64_t suspend2_us = 0;
    std::uint64_t snap2_us = 0;
    std::uint64_t stw2_pause_us = 0;
    const std::uint64_t cid = state->cycle_id;
    const std::uint32_t cid32 = static_cast<std::uint32_t>(cid);
    const std::uint16_t tenuring_threshold = state->tenuring_threshold;
    const bool is_minor = state->is_minor;
    const std::uint32_t old_cutoff = state->old_cutoff;

    // 1. Build BiBOP O(1) directory & mark bitmaps off-STW (zero track_head_ walk!).
    std::size_t num_chunks = 0;
    std::size_t total_bits = 0;
    std::size_t total_granules = 0;
    std::size_t max_non_leaf_slots = 0;
    for (const SlabChunk* c = state->chunks_head; c != nullptr; c = c->next) {
        ++num_chunks;
        total_bits += c->slot_count;
        if (!c->is_leaf_slab) {
            max_non_leaf_slots += c->slot_count;
        }
        const auto lo = reinterpret_cast<std::uintptr_t>(c);
        const auto hi = lo + c->size;
        const std::uintptr_t g0 = lo >> kBiBopGranuleShift;
        const std::uintptr_t g1 = (hi > lo ? (hi - 1u) : lo) >> kBiBopGranuleShift;
        total_granules += (g1 - g0 + 1u);
    }

    const std::size_t large_count = state->large_entries.size;
    GenStatsAccum gen{};

    if (total_bits > 0 || large_count > 0) {
        const std::size_t dir_cap =
            num_chunks > 0 ? next_pow2_sz(std::max<std::size_t>(512, total_granules * 4)) : 0;
        const std::size_t dir_mask = dir_cap > 0 ? (dir_cap - 1u) : 0;
        const std::size_t mark_words = (total_bits + 63u) / 64u;
        const std::size_t large_mark_words = (large_count + 63u) / 64u;
        const std::size_t dyn_count = state->dyn_snaps.size;
        const std::size_t dyn_hash_cap =
            dyn_count > 0 ? next_pow2_sz(std::max<std::size_t>(64, dyn_count * 4)) : 0;
        const std::size_t dyn_hash_mask = dyn_hash_cap > 0 ? (dyn_hash_cap - 1u) : 0;
        const std::size_t dyn_diff_words = (dyn_count + 63u) / 64u;

        const bool need_stw2 = is_async || state->peer_count_stw1 > 0;
        std::size_t dirty_cap = 0;
        if (need_stw2) {
            std::size_t max_region_bytes = SlabAllocator::kMaxSlabSize;
            for (const SlabChunk* c = state->chunks_head; c != nullptr; c = c->next) {
                if (!c->is_leaf_slab && c->size > max_region_bytes) {
                    max_region_bytes = c->size;
                }
            }
            for (std::size_t i = 0; i < state->ww_regions.size; ++i) {
                if (state->ww_regions.data[i].size > max_region_bytes) {
                    max_region_bytes = state->ww_regions.data[i].size;
                }
            }
            dirty_cap = (max_region_bytes + 4095u) / 4096u + 64u;
        }

        const std::size_t work_cap =
            is_minor ? (state->young_objs.size + 16u) : (max_non_leaf_slots + large_count + 16u);
        const std::size_t dead_cap =
            (is_minor ? state->young_objs.size : (total_bits + large_count)) + 16u;

        const std::size_t chunks_bytes = align_up_8(num_chunks * sizeof(BiBopChunkMeta));
        const std::size_t dir_bytes = align_up_8(dir_cap * sizeof(BiBopDirEntry));
        const std::size_t mark_bytes = align_up_8(mark_words * sizeof(std::uint64_t));
        const std::size_t large_mark_bytes = align_up_8(large_mark_words * sizeof(std::uint64_t));
        const std::size_t dyn_hash_bytes = align_up_8(dyn_hash_cap * sizeof(WinDynHashEntry));
        const std::size_t dyn_diff_bytes = align_up_8(dyn_diff_words * sizeof(std::uint64_t));
        const std::size_t work_bytes = align_up_8(work_cap * sizeof(AllocHeader*));
        const std::size_t dead_bytes = align_up_8(dead_cap * sizeof(AllocHeader*));
        const std::size_t dirty_bytes = align_up_8(dirty_cap * sizeof(void*));
        const std::size_t scratch_bytes =
            chunks_bytes + dir_bytes + mark_bytes + large_mark_bytes +
            dyn_hash_bytes + dyn_diff_bytes + work_bytes + dead_bytes + dirty_bytes;

        void* scratch = VirtualAlloc(nullptr, scratch_bytes,
                                     MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        const bool alloc_ok = (scratch != nullptr);
        const bool dirty_buf_ok = need_stw2 && alloc_ok && (dirty_cap > 0);

        if (alloc_ok) {
            std::byte* sp = static_cast<std::byte*>(scratch);
            auto* chunks = reinterpret_cast<BiBopChunkMeta*>(sp); sp += chunks_bytes;
            auto* dir = reinterpret_cast<BiBopDirEntry*>(sp); sp += dir_bytes;
            auto* mark_bits = reinterpret_cast<std::uint64_t*>(sp); sp += mark_bytes;
            auto* large_mark_bits = reinterpret_cast<std::uint64_t*>(sp); sp += large_mark_bytes;
            auto* dyn_hash = reinterpret_cast<WinDynHashEntry*>(sp); sp += dyn_hash_bytes;
            auto* dyn_diffed = reinterpret_cast<std::uint64_t*>(sp); sp += dyn_diff_bytes;
            auto** worklist = reinterpret_cast<AllocHeader**>(sp); sp += work_bytes;
            auto** dead_list = reinterpret_cast<AllocHeader**>(sp); sp += dead_bytes;
            auto** dirty_buf = reinterpret_cast<void**>(sp);
            std::size_t work_tail = 0;
            std::size_t dead_count = 0;

            if (num_chunks > 0) {
                build_bibop_dir(state->chunks_head, chunks, num_chunks, dir, dir_cap);
            }
            if (dyn_hash_cap > 0) {
                for (std::size_t s = 0; s < dyn_count; ++s) {
                    const AllocHeader* key = state->dyn_snaps.data[s].hdr;
                    std::size_t slot = win_hash_ptr(key, dyn_hash_mask);
                    while (dyn_hash[slot].snap_idx_plus1 != 0) {
                        slot = (slot + 1u) & dyn_hash_mask;
                    }
                    dyn_hash[slot] = WinDynHashEntry{key, static_cast<std::uint32_t>(s + 1u)};
                }
            }

            std::uintptr_t large_min = ~std::uintptr_t{0};
            std::uintptr_t large_max = 0;
            if (large_count > 0) {
                bibop_heapsort_large(state->large_entries.data, large_count);
                large_min = state->large_entries.data[0].start;
                for (std::size_t i = 0; i < large_count; ++i) {
                    if (state->large_entries.data[i].end > large_max) {
                        large_max = state->large_entries.data[i].end;
                    }
                }
            }

            auto is_hdr_marked = [&](const AllocHeader* hdr) noexcept -> bool {
                if (SlabAllocator::is_small_class(hdr->size_class)) {
                    std::uint32_t ci = 0;
                    std::uint32_t sidx = 0;
                    if (num_chunks > 0 &&
                        bibop_lookup_small(dir, dir_mask, chunks,
                                           reinterpret_cast<std::uintptr_t>(hdr->payload), ci, sidx)) {
                        return bibop_bit_test(
                            mark_bits, static_cast<std::size_t>(chunks[ci].mark_bit_base) + sidx);
                    }
                    return false;
                }
                if (large_count > 0) {
                    const std::size_t li = bibop_find_large(
                        state->large_entries.data, large_count,
                        reinterpret_cast<std::uintptr_t>(hdr->payload));
                    if (li != kNotFound) {
                        return bibop_bit_test(large_mark_bits, li);
                    }
                }
                return false;
            };

            auto mark_addr = [&](std::uintptr_t addr) noexcept {
                if (addr == 0) {
                    return;
                }
                if (num_chunks > 0) {
                    std::uint32_t ci = 0;
                    std::uint32_t sidx = 0;
                    if (bibop_lookup_small(dir, dir_mask, chunks, addr, ci, sidx)) {
                        const BiBopChunkMeta& cm = chunks[ci];
                        auto* hdr = reinterpret_cast<AllocHeader*>(
                            cm.slots_start + (static_cast<std::size_t>(sidx) << cm.slot_shift));
                        if (!is_active_header(hdr) ||
                            (hdr->reserved_flags & AllocHeader::kFlagTracked) == 0 ||
                            hdr->birth_cycle > cid32) {
                            return;
                        }
                        const auto p_start = reinterpret_cast<std::uintptr_t>(hdr->payload);
                        const std::size_t p_span = hdr->payload_size > 0 ? hdr->payload_size : 1;
                        if (addr < p_start || addr >= p_start + p_span) {
                            return;
                        }
                        if (is_minor && hdr->birth_cycle < old_cutoff) {
                            return;
                        }
                        const std::size_t bidx = static_cast<std::size_t>(cm.mark_bit_base) + sidx;
                        if (!bibop_bit_test_and_set(mark_bits, bidx) && !cm.is_leaf_slab &&
                            work_tail < work_cap) {
                            worklist[work_tail++] = hdr;
                        }
                        return;
                    }
                }
                if (large_count > 0 && addr >= large_min && addr < large_max) {
                    const std::size_t li = bibop_find_large(state->large_entries.data, large_count, addr);
                    if (li == kNotFound) {
                        return;
                    }
                    AllocHeader* hdr = state->large_entries.data[li].hdr;
                    if (is_minor && hdr->birth_cycle < old_cutoff) {
                        return;
                    }
                    if (!bibop_bit_test_and_set(large_mark_bits, li)) {
                        const TypeDescriptor* desc = hdr->desc;
                        if ((desc == nullptr || !desc->is_leaf) && work_tail < work_cap) {
                            worklist[work_tail++] = hdr;
                        }
                    }
                }
            };

            auto scan_hdr_concurrent = [&](const AllocHeader* hdr) noexcept {
                const TypeDescriptor* desc = hdr->desc;
                if (desc != nullptr && !desc->conservative_scan) {
                    const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                    for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                        const void* target = nullptr;
                        std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                        if (target != nullptr) {
                            mark_addr(reinterpret_cast<std::uintptr_t>(target));
                        }
                    }
                    if (desc->dyn_field_count > 0 && dyn_hash_cap > 0) {
                        const std::size_t sidx = win_dyn_hash_find(dyn_hash, dyn_hash_mask, hdr);
                        if (sidx != kNotFound) {
                            const WinDynSnap& ds = state->dyn_snaps.data[sidx];
                            for (std::size_t k = 0; k < ds.edge_count; ++k) {
                                mark_addr(state->dyn_edges.data[ds.edge_begin + k]);
                            }
                        }
                    }
                } else {
                    const auto s = reinterpret_cast<std::uintptr_t>(hdr->payload);
                    const std::size_t span = hdr->payload_size > 0 ? hdr->payload_size : 1;
                    const std::uintptr_t a_start = align_up_8(s);
                    for (std::uintptr_t addr = a_start; addr + sizeof(std::uintptr_t) <= s + span;
                         addr += sizeof(std::uintptr_t)) {
                        std::uintptr_t word = 0;
                        std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                        mark_addr(word);
                    }
                }
            };

            // Seed from STW #1 root snapshot.
            for (std::size_t i = 0; i < state->roots.size; ++i) {
                mark_addr(state->roots.data[i]);
            }

            // Seed Minor GC from dirty card-table Old->Young entries + unbarriered Old objects.
            if (is_minor) {
                for (std::size_t ci = 0; ci < num_chunks; ++ci) {
                    const BiBopChunkMeta& cm = chunks[ci];
                    if (cm.is_leaf_slab || cm.slot_count == 0) {
                        continue;
                    }
                    std::uintptr_t card_addr = cm.slots_start & ~(kCardSize - 1u);
                    while (card_addr < cm.hi) {
                        const std::size_t idx = (card_addr >> detail::kCardShift) & detail::kCardTableMask;
                        if ((idx & 7u) == 0u && idx + 8u <= detail::kCardTableSize &&
                            card_addr + 8u * kCardSize <= cm.hi) {
                            std::uint8_t any = 0;
                            for (std::size_t k = 0; k < 8u; ++k) {
                                any |= detail::g_card_table[idx + k].load(std::memory_order_relaxed);
                            }
                            if (any == 0) {
                                card_addr += 8u * kCardSize;
                                continue;
                            }
                        }
                        if (detail::g_card_table[idx].load(std::memory_order_relaxed) != 0) {
                            const std::uintptr_t card_end =
                                std::min<std::uintptr_t>(cm.hi, card_addr + kCardSize);
                            const std::uint32_t s_begin =
                                card_addr > cm.slots_start
                                    ? static_cast<std::uint32_t>((card_addr - cm.slots_start) >> cm.slot_shift)
                                    : 0u;
                            const std::uint32_t s_end = std::min<std::uint32_t>(
                                cm.slot_count,
                                static_cast<std::uint32_t>((card_end - 1u - cm.slots_start) >> cm.slot_shift) + 1u);
                            for (std::uint32_t sidx = s_begin; sidx < s_end; ++sidx) {
                                const auto* hdr = reinterpret_cast<const AllocHeader*>(
                                    cm.slots_start + (static_cast<std::size_t>(sidx) << cm.slot_shift));
                                if (!is_active_header(hdr) ||
                                    (hdr->reserved_flags & AllocHeader::kFlagTracked) == 0 ||
                                    hdr->birth_cycle >= old_cutoff) {
                                    continue;
                                }
                                const TypeDescriptor* desc = hdr->desc;
                                if (desc != nullptr && !desc->conservative_scan && !desc->is_leaf &&
                                    !desc->has_unbarriered_ptrs && desc->dyn_field_count == 0) {
                                    const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                                    for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                                        const void* target = nullptr;
                                        std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                                        if (target != nullptr) {
                                            mark_addr(reinterpret_cast<std::uintptr_t>(target));
                                        }
                                    }
                                }
                            }
                        }
                        card_addr += kCardSize;
                    }
                }
                for (std::size_t li = 0; li < large_count; ++li) {
                    const BiBopLargeEntry& le = state->large_entries.data[li];
                    const AllocHeader* hdr = le.hdr;
                    if (hdr->birth_cycle >= old_cutoff) {
                        continue;
                    }
                    const TypeDescriptor* desc = hdr->desc;
                    if (desc != nullptr && !desc->conservative_scan && !desc->is_leaf &&
                        !desc->has_unbarriered_ptrs && desc->dyn_field_count == 0) {
                        if (card_is_dirty_range(le.start, le.end)) {
                            const auto* obj_base = static_cast<const std::byte*>(hdr->payload);
                            for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                                const void* target = nullptr;
                                std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                                if (target != nullptr) {
                                    mark_addr(reinterpret_cast<std::uintptr_t>(target));
                                }
                            }
                        }
                    }
                }
                for (std::size_t i = 0; i < state->unbarriered_old.size; ++i) {
                    scan_hdr_concurrent(state->unbarriered_old.data[i]);
                }
            }

            // Concurrent BFS marking (all peer threads running!).
            std::size_t work_head = 0;
            while (work_head < work_tail) {
                scan_hdr_concurrent(worklist[work_head++]);
            }

            // 3. STW #2 Remark: O(dirty_pages) using direct BiBOP slot math (zero binary search!).
            if (need_stw2) {
                const std::uint64_t stw2_start = now_us();
                prepare_and_suspend(snapshot_session_, is_async ? 0 : self_sp_floor);
                const std::uint64_t suspend2_done = now_us();
                suspend2_us = suspend2_done - stw2_start;

                auto scan_obj_direct = [&](const AllocHeader* h, bool include_dyn) noexcept {
                    const TypeDescriptor* desc = h->desc;
                    if (desc != nullptr && !desc->conservative_scan) {
                        const auto* obj_base = static_cast<const std::byte*>(h->payload);
                        for (std::size_t p_i = 0; p_i < desc->ptr_offset_count; ++p_i) {
                            const void* target = nullptr;
                            std::memcpy(&target, obj_base + desc->ptr_offsets[p_i], sizeof(target));
                            if (target != nullptr) {
                                mark_addr(reinterpret_cast<std::uintptr_t>(target));
                            }
                        }
                        if (include_dyn) {
                            struct RawMarkCtx {
                                decltype(&mark_addr) fn;
                            };
                            auto cb = [](const void* ptr, void* raw_ctx) noexcept {
                                if (ptr != nullptr) {
                                    (*static_cast<RawMarkCtx*>(raw_ctx)->fn)(
                                        reinterpret_cast<std::uintptr_t>(ptr));
                                }
                            };
                            RawMarkCtx rctx{&mark_addr};
                            for (std::size_t d_i = 0; d_i < desc->dyn_field_count; ++d_i) {
                                desc->dyn_fields[d_i].scan(
                                    obj_base + desc->dyn_fields[d_i].offset, cb, &rctx);
                            }
                        }
                    } else {
                        const auto s = reinterpret_cast<std::uintptr_t>(h->payload);
                        const std::size_t span = h->payload_size > 0 ? h->payload_size : 1;
                        const std::uintptr_t a_start = align_up_8(s);
                        for (std::uintptr_t addr = a_start; addr + sizeof(std::uintptr_t) <= s + span;
                             addr += sizeof(std::uintptr_t)) {
                            std::uintptr_t word = 0;
                            std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                            mark_addr(word);
                        }
                    }
                };

                // (a) Re-scan roots (SKIP ts.is_self when async so reaper stack never false-roots).
                for (const detail::RootChunk* chunk = root_chunks_head_.load(std::memory_order_acquire);
                     chunk != nullptr; chunk = chunk->next) {
                    const std::size_t raw_used = chunk->used.load(std::memory_order_acquire);
                    const std::size_t limit = raw_used < detail::RootChunk::kSlots
                                                  ? raw_used
                                                  : detail::RootChunk::kSlots;
                    for (std::size_t i = 0; i < limit; ++i) {
                        void** slot = chunk->slots[i].slot_ptr.load(std::memory_order_acquire);
                        if (slot != nullptr) {
                            void* val = nullptr;
                            std::memcpy(&val, slot, sizeof(val));
                            mark_addr(reinterpret_cast<std::uintptr_t>(val));
                        }
                    }
                }
                for (std::size_t i = 0; i < snapshot_session_.count; ++i) {
                    const ThreadSnapshot& ts = snapshot_session_.snapshots[i];
                    if (!ts.valid || (is_async && ts.is_self)) {
                        continue;
                    }
                    for (std::size_t r = 0; r < ts.reg_count; ++r) {
                        mark_addr(static_cast<std::uintptr_t>(ts.regs[r]));
                    }
                    const std::uintptr_t a_start = align_up_8(ts.stack_lo);
                    for (std::uintptr_t addr = a_start; addr + sizeof(std::uintptr_t) <= ts.stack_hi;
                         addr += sizeof(std::uintptr_t)) {
                        std::uintptr_t word = 0;
                        std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                        mark_addr(word);
                    }
                }
                if (config_.scan_globals) {
                    const auto self_lo = reinterpret_cast<std::uintptr_t>(this);
                    const auto self_hi = self_lo + sizeof(Collector);
                    for (std::size_t g = 0; g < global_range_count_; ++g) {
                        const std::uintptr_t a_start = align_up_8(global_ranges_[g].start);
                        for (std::uintptr_t addr = a_start;
                             addr + sizeof(std::uintptr_t) <= global_ranges_[g].end;
                             addr += sizeof(std::uintptr_t)) {
                            if (addr >= self_lo && addr < self_hi) {
                                continue;
                            }
                            std::uintptr_t word = 0;
                            std::memcpy(&word, reinterpret_cast<const void*>(addr), sizeof(word));
                            mark_addr(word);
                        }
                    }
                }

                // (b) Scan newly allocated objects sitting in intake_shards_.
                for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
                    for (AllocHeader* h = intake_shards_[i].stack.peek_unsafe();
                         h != nullptr;
                         h = h->intake_next) {
                        if (is_active_header(h)) {
                            scan_obj_direct(h, true);
                        }
                    }
                }

                // (c) Query GetWriteWatch(WRITE_WATCH_FLAG_RESET) on non-leaf slabs in O(1) per page.
                auto rescan_slab_range = [&](const BiBopChunkMeta& cm,
                                             std::uintptr_t r_lo,
                                             std::uintptr_t r_hi) noexcept {
                    if (cm.slot_count == 0 || r_hi <= cm.slots_start || r_lo >= cm.hi) {
                        return;
                    }
                    const std::uintptr_t clamped_lo = std::max<std::uintptr_t>(r_lo, cm.slots_start);
                    const std::uintptr_t clamped_hi = std::min<std::uintptr_t>(r_hi, cm.hi);
                    const std::uint32_t s_begin =
                        static_cast<std::uint32_t>((clamped_lo - cm.slots_start) >> cm.slot_shift);
                    const std::uint32_t s_end = std::min<std::uint32_t>(
                        cm.slot_count,
                        static_cast<std::uint32_t>((clamped_hi - 1u - cm.slots_start) >> cm.slot_shift) + 1u);
                    for (std::uint32_t sidx = s_begin; sidx < s_end; ++sidx) {
                        const auto* hdr = reinterpret_cast<const AllocHeader*>(
                            cm.slots_start + (static_cast<std::size_t>(sidx) << cm.slot_shift));
                        if (!is_active_header(hdr) ||
                            (hdr->reserved_flags & AllocHeader::kFlagTracked) == 0 ||
                            hdr->birth_cycle > cid32) {
                            continue;
                        }
                        const std::size_t bidx = static_cast<std::size_t>(cm.mark_bit_base) + sidx;
                        const bool need_rescan = is_minor
                                                     ? (hdr->birth_cycle < old_cutoff || bibop_bit_test(mark_bits, bidx))
                                                     : bibop_bit_test(mark_bits, bidx);
                        if (need_rescan) {
                            scan_obj_direct(hdr, false);
                        }
                    }
                };

                for (std::size_t ci = 0; ci < num_chunks; ++ci) {
                    const BiBopChunkMeta& cm = chunks[ci];
                    if (cm.is_leaf_slab) {
                        continue;
                    }
                    void* base = const_cast<SlabChunk*>(cm.chunk);
                    const std::size_t sz = cm.chunk->size;
                    if (!dirty_buf_ok) {
                        rescan_slab_range(cm, cm.slots_start, cm.hi);
                        continue;
                    }
                    ULONG_PTR dirty_cnt = static_cast<ULONG_PTR>(dirty_cap);
                    ULONG gran = 4096;
                    const UINT rc = GetWriteWatch(WRITE_WATCH_FLAG_RESET, base, sz,
                                                  dirty_buf, &dirty_cnt, &gran);
                    if (rc != 0 || dirty_cnt >= static_cast<ULONG_PTR>(dirty_cap)) {
                        rescan_slab_range(cm, cm.slots_start, cm.hi);
                        continue;
                    }
                    const std::size_t page_span = gran > 0 ? static_cast<std::size_t>(gran) : 4096u;
                    for (ULONG_PTR d = 0; d < dirty_cnt; ++d) {
                        const auto p_lo = reinterpret_cast<std::uintptr_t>(dirty_buf[d]);
                        rescan_slab_range(cm, p_lo, p_lo + page_span);
                    }
                }

                for (std::size_t i = 0; i < state->ww_regions.size; ++i) {
                    void* base = state->ww_regions.data[i].base;
                    const std::size_t sz = state->ww_regions.data[i].size;
                    bool is_dirty = true;
                    if (dirty_buf_ok) {
                        ULONG_PTR dirty_cnt = static_cast<ULONG_PTR>(dirty_cap);
                        ULONG gran = 4096;
                        const UINT rc = GetWriteWatch(WRITE_WATCH_FLAG_RESET, base, sz,
                                                      dirty_buf, &dirty_cnt, &gran);
                        is_dirty = (rc != 0 || dirty_cnt > 0);
                    }
                    if (is_dirty) {
                        const auto* hdr = static_cast<const AllocHeader*>(base);
                        if (is_active_header(hdr) &&
                            (hdr->reserved_flags & AllocHeader::kFlagTracked) != 0 &&
                            hdr->birth_cycle <= cid32) {
                            const bool need_rescan =
                                is_minor ? (hdr->birth_cycle < old_cutoff || is_hdr_marked(hdr))
                                         : is_hdr_marked(hdr);
                            if (need_rescan) {
                                scan_obj_direct(hdr, false);
                            }
                        }
                    }
                }

                // (d) Diff dynamic containers against STW #1 snapshot.
                struct DynDiffCtx {
                    const std::uintptr_t* snap_edges;
                    std::size_t snap_begin;
                    std::size_t snap_count;
                    std::uintptr_t min_vm;
                    std::uintptr_t max_vm;
                    std::size_t cursor;
                    decltype(&mark_addr) mark_fn;
                };
                auto diff_cb = [](const void* ptr, void* raw_ctx) noexcept {
                    if (ptr == nullptr) {
                        return;
                    }
                    auto* dctx = static_cast<DynDiffCtx*>(raw_ctx);
                    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
                    if (addr < dctx->min_vm || addr >= dctx->max_vm) {
                        return;
                    }
                    const std::size_t k = dctx->cursor++;
                    if (k >= dctx->snap_count || addr != dctx->snap_edges[dctx->snap_begin + k]) {
                        (*dctx->mark_fn)(addr);
                    }
                };
                for (std::size_t s = 0; s < dyn_count; ++s) {
                    const WinDynSnap& ds = state->dyn_snaps.data[s];
                    const bool should_diff =
                        (is_minor && ds.hdr->birth_cycle < old_cutoff) || is_hdr_marked(ds.hdr);
                    if (!should_diff) {
                        continue;
                    }
                    const TypeDescriptor* desc = ds.hdr->desc;
                    if (desc != nullptr && !desc->conservative_scan && desc->dyn_field_count > 0) {
                        DynDiffCtx dctx{state->dyn_edges.data, ds.edge_begin, ds.edge_count,
                                        state->stw1_min_vm, state->stw1_max_vm, 0, &mark_addr};
                        const auto* obj_base = static_cast<const std::byte*>(ds.hdr->payload);
                        for (std::size_t d_i = 0; d_i < desc->dyn_field_count; ++d_i) {
                            desc->dyn_fields[d_i].scan(
                                obj_base + desc->dyn_fields[d_i].offset, diff_cb, &dctx);
                        }
                        (void)bibop_bit_test_and_set(dyn_diffed, s);
                    }
                }

                // (e) Drain newly pushed worklist items to fixpoint inside STW #2.
                while (work_head < work_tail) {
                    const AllocHeader* hdr = worklist[work_head++];
                    bool scan_dyn = false;
                    const TypeDescriptor* desc = hdr->desc;
                    if (desc != nullptr && !desc->conservative_scan && desc->dyn_field_count > 0) {
                        const std::size_t sidx = win_dyn_hash_find(dyn_hash, dyn_hash_mask, hdr);
                        if (sidx == kNotFound || !bibop_bit_test_and_set(dyn_diffed, sidx)) {
                            scan_dyn = true;
                        }
                    }
                    scan_obj_direct(hdr, scan_dyn);
                }

                resume_and_cleanup(snapshot_session_);
                const std::uint64_t resume2_done = now_us();
                stw2_pause_us = resume2_done - stw2_start;
                snap2_us = resume2_done - suspend2_done;
            }

            // 4. Off-STW sweep & Tarjan SCC topological ordering.
            auto handle_swept = [&](AllocHeader* hdr, bool survived) noexcept {
                accumulate_gen_stats(gen, hdr->birth_cycle, hdr->block_size,
                                     cid, tenuring_threshold, survived);
                if (!survived && dead_count < dead_cap) {
                    dead_list[dead_count++] = hdr;
                }
            };

            if (!is_minor) {
                for (std::size_t ci = 0; ci < num_chunks; ++ci) {
                    const BiBopChunkMeta& cm = chunks[ci];
                    for (std::uint32_t sidx = 0; sidx < cm.slot_count; ++sidx) {
                        auto* hdr = reinterpret_cast<AllocHeader*>(
                            cm.slots_start + (static_cast<std::size_t>(sidx) << cm.slot_shift));
                        if (!is_active_header(hdr) ||
                            (hdr->reserved_flags & AllocHeader::kFlagTracked) == 0 ||
                            hdr->birth_cycle > cid32) {
                            continue;
                        }
                        handle_swept(hdr, bibop_bit_test(
                            mark_bits, static_cast<std::size_t>(cm.mark_bit_base) + sidx));
                    }
                }
                for (std::size_t li = 0; li < large_count; ++li) {
                    handle_swept(state->large_entries.data[li].hdr,
                                 bibop_bit_test(large_mark_bits, li));
                }
            } else {
                for (std::size_t i = 0; i < state->young_objs.size; ++i) {
                    AllocHeader* hdr = state->young_objs.data[i];
                    if (is_active_header(hdr)) {
                        handle_swept(hdr, is_hdr_marked(hdr));
                    }
                }
            }

            push_dead_list_ordered_win(dead_list, dead_count,
                                       config_.ordered_destruction,
                                       pending_deletes_, pending_delete_count_, stats);
            VirtualFree(scratch, 0, MEM_RELEASE);
        }
    }

    stats.suspend_us = state->suspend1_us + suspend2_us;
    stats.fork_us = state->snap1_us + snap2_us;
    stats.stw_pause_us = state->stw1_pause_us + stw2_pause_us;
    stats.trace_time_us = now_us() - trace_start;
    apply_gen_stats(stats, gen);
    stats.total_time_us = now_us() - state->start_us;
    state->release();

    const std::size_t allocs = allocator_.alloc_count();
    const std::size_t pend = pending_delete_count_.load(std::memory_order_acquire);
    stats.live_objects = allocs > pend ? allocs - pend : 0;
    if (!stats.is_minor_gc) {
        update_pacing_after_cycle(stats.heap_after_bytes, now_us());
    } else {
        last_gc_end_us_.store(now_us(), std::memory_order_relaxed);
        last_gc_total_alloc_bytes_.store(allocator_.total_bytes_allocated(),
                                         std::memory_order_relaxed);
        refresh_pacing_target();
    }
    stats.next_trigger_bytes = next_trigger_bytes_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        last_stats_ = stats;
    }

    if (logger_.level() != GcLogLevel::Off) {
        GcLogRecord p_rec{};
        p_rec.kind = GcLogEventKind::Pause;
        p_rec.pause.cycle_id = stats.cycle_id;
        p_rec.pause.uptime_us = uptime_us();
        p_rec.pause.is_async = is_async;
        p_rec.pause.cause = stats.trigger_cause;
        p_rec.pause.threads_snapshotted = stats.threads_snapshotted;
        p_rec.pause.adopted_objects = stats.adopted_objects;
        p_rec.pause.suspend_us = stats.suspend_us;
        p_rec.pause.fork_us = stats.fork_us;
        p_rec.pause.stw_pause_us = stats.stw_pause_us;
        (void)logger_.enqueue(p_rec);

        GcLogRecord t_rec{};
        t_rec.kind = GcLogEventKind::Trace;
        t_rec.trace.cycle_id = stats.cycle_id;
        t_rec.trace.uptime_us = uptime_us();
        t_rec.trace.child_pid = stats.child_pid;
        t_rec.trace.tenuring_threshold = tenuring_threshold;
        t_rec.trace.trace_time_us = stats.trace_time_us;
        t_rec.trace.collected_objects = stats.collected_objects;
        t_rec.trace.bytes_reclaimed = stats.bytes_reclaimed;
        t_rec.trace.heap_before_bytes = stats.heap_before_bytes;
        t_rec.trace.heap_after_bytes = stats.heap_after_bytes;
        t_rec.trace.live_objects = stats.live_objects;
        t_rec.trace.eden = stats.eden;
        t_rec.trace.survivor = stats.survivor;
        t_rec.trace.old_gen = stats.old_gen;
        t_rec.trace.promoted_objects = stats.promoted_objects;
        t_rec.trace.promoted_bytes = stats.promoted_bytes;
        t_rec.trace.age_objects = stats.age_objects;
        t_rec.trace.age_bytes = stats.age_bytes;
        (void)logger_.enqueue(t_rec);
    }

    return stats;
}

#endif  // defined(_WIN32)

CollectionStats Collector::collect() {
    return collect_with_cause(GcTriggerCause::ManualSync, false);
}

CollectionStats Collector::collect_minor() {
    return collect_with_cause(GcTriggerCause::ManualSync, true);
}

CollectionStats Collector::collect_with_cause(GcTriggerCause cause, bool is_minor) {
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
    volatile int sp_floor_marker = 0;
    const auto sp_floor = reinterpret_cast<std::uintptr_t>(&sp_floor_marker);
    if (void* win_state = start_win_cycle(false, cause, is_minor, sp_floor, cycle_start_us);
        win_state != nullptr) {
        stats = run_win_concurrent_cycle(win_state, false, sp_floor);
    } else {
        const std::uint16_t tenuring_threshold = logger_.tenuring_threshold();
        std::uint64_t cid = 0;
        std::uint64_t suspend_us = 0;
        std::uint64_t snap_us = 0;
        std::size_t threads_snapshotted = 0;
        std::size_t adopted_objects = 0;
        WinSnapshot* snap = nullptr;
        {
            std::lock_guard<std::mutex> track_lock(track_mutex_);
            const std::uint64_t stw_start = now_us();
            prepare_and_suspend(snapshot_session_, sp_floor);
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
            snap = capture_win_snapshot(old_track_head_, young_track_head_, adopted_shards, kNumIntakeShards,
                                        snapshot_session_, global_ranges_, global_range_count_,
                                        config_.scan_globals, root_chunks_head_.load(std::memory_order_acquire), cycle_start_us, stw_start);
            resume_and_cleanup(snapshot_session_);
            snap_us = now_us() - snap_start;
            for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
                adopted_objects += splice_adopted_locked(adopted_shards[i]);
            }
            promote_young_to_old_locked(static_cast<std::uint32_t>(cid + 1));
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
                    }
                    push_dead_ordered_win(snap->entries.data, count, marked.data,
                                          config_.ordered_destruction,
                                          pending_deletes_, pending_delete_count_, stats,
                                          &snap->edges);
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
    }
#else
    const ForkCycle cycle = start_fork_cycle(false, cause, is_minor);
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
    if (!stats.is_minor_gc) {
        update_pacing_after_cycle(stats.heap_after_bytes, now_us());
    } else {
        last_gc_end_us_.store(now_us(), std::memory_order_relaxed);
        last_gc_total_alloc_bytes_.store(allocator_.total_bytes_allocated(), std::memory_order_relaxed);
        refresh_pacing_target();
    }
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
    return collect_async_with_cause(GcTriggerCause::ManualAsync, false);
}

bool Collector::collect_minor_async() {
    return collect_async_with_cause(GcTriggerCause::ManualAsync, true);
}

bool Collector::collect_async_with_cause(GcTriggerCause cause, bool is_minor) {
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
    volatile int sp_floor_marker = 0;
    const auto sp_floor = reinterpret_cast<std::uintptr_t>(&sp_floor_marker);
    if (void* win_state = start_win_cycle(true, cause, is_minor, sp_floor, start_us);
        win_state != nullptr) {
        reaper_thread_ = std::thread([this, win_state]() noexcept {
            (void)run_win_concurrent_cycle(win_state, true, 0);
            collecting_.store(false, std::memory_order_release);
        });
        return true;
    }

    const std::uint16_t tenuring_threshold = logger_.tenuring_threshold();
    std::uint64_t cid = 0;
    std::uint64_t suspend_us = 0;
    std::uint64_t snap_us = 0;
    std::size_t threads_snapshotted = 0;
    std::size_t adopted_objects = 0;
    WinSnapshot* snap = nullptr;
    {
        std::lock_guard<std::mutex> track_lock(track_mutex_);
        const std::uint64_t stw_start = now_us();
        prepare_and_suspend(snapshot_session_, sp_floor);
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
        snap = capture_win_snapshot(old_track_head_, young_track_head_, adopted_shards, kNumIntakeShards,
                                    snapshot_session_, global_ranges_, global_range_count_,
                                    config_.scan_globals, root_chunks_head_.load(std::memory_order_acquire), start_us, stw_start);
        resume_and_cleanup(snapshot_session_);
        snap_us = now_us() - snap_start;
        for (std::size_t i = 0; i < kNumIntakeShards; ++i) {
            adopted_objects += splice_adopted_locked(adopted_shards[i]);
        }
        promote_young_to_old_locked(static_cast<std::uint32_t>(cid + 1));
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
                }
                push_dead_ordered_win(snap->entries.data, count, marked.data,
                                      config_.ordered_destruction,
                                      pending_deletes_, pending_delete_count_, stats,
                                      &snap->edges);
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
    const ForkCycle cycle = start_fork_cycle(true, cause, is_minor);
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
                                             std::size_t count,
                                             bool preordered) noexcept {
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
    if (!preordered && config_.ordered_destruction) {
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
        // Append to tail to preserve LIFO topological pop order, and keep any
        // cycle SCC atomic across chunk boundaries via kFlagCycleContinue.
        AllocHeader* tail = nullptr;
        std::size_t popped = 0;
        for (;;) {
            AllocHeader* hdr = pending_deletes_.pop();
            if (hdr == nullptr) {
                break;
            }
            hdr->delete_next = nullptr;
            if (tail != nullptr) {
                tail->delete_next = hdr;
            } else {
                list = hdr;
            }
            tail = hdr;
            ++popped;
            const bool cycle_cont = (hdr->reserved_flags & AllocHeader::kFlagCycleContinue) != 0;
            if (popped >= max_count && !cycle_cont) {
                break;
            }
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
    bool all_preordered = true;

    while (list != nullptr) {
        AllocHeader* hdr = list;
        list = list->delete_next;
        hdr->delete_next = nullptr;
        if ((hdr->reserved_flags & AllocHeader::kFlagPreordered) == 0) {
            all_preordered = false;
        }
        hdr->reserved_flags = 0;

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
        destroy_and_deallocate_batch(heap_buf.data(), deleted, all_preordered);
    } else {
        deleted = inline_len;
        destroy_and_deallocate_batch(inline_buf, deleted, all_preordered);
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
            if (young_track_head_ != nullptr) {
                young_track_tail_->track_next = old_track_head_;
                if (old_track_head_ != nullptr) {
                    old_track_head_->track_prev = young_track_tail_;
                }
                list = young_track_head_;
            } else {
                list = old_track_head_;
            }
            young_track_head_ = nullptr;
            young_track_tail_ = nullptr;
            old_track_head_ = nullptr;
            old_gen_cutoff_cycle_ = 0;
            minor_cycles_since_major_ = 0;
            clear_special_locked();
            clear_card_table();
#if defined(_WIN32)
            win_clear_special_locked();
#endif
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
