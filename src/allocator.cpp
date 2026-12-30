#include "gruagach/allocator.hpp"
#include "gruagach/thread_snapshot.hpp"

#include <algorithm>
#include <cassert>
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
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

namespace gruagach {

struct ThreadSlabCache {
    SlabAllocator* owner = nullptr;
    std::uint32_t owner_slot = SlabAllocator::kInvalidSlot;
    std::uint64_t owner_gen = 0;
    std::uint32_t shard_idx = 0;

    SlabAllocator::DirectStatSlot* stat_slot = nullptr;
    std::int64_t local_bytes = 0;
    std::int64_t local_count = 0;
    std::uint64_t local_total_alloc_bytes = 0;

    std::array<AllocHeader*, SlabAllocator::kTotalSmallClasses> heads{};
    std::array<std::uint16_t, SlabAllocator::kTotalSmallClasses> counts{};

    void reset_local() noexcept {
        heads.fill(nullptr);
        counts.fill(0);
        owner = nullptr;
        owner_slot = SlabAllocator::kInvalidSlot;
        owner_gen = 0;
        stat_slot = nullptr;
        local_bytes = 0;
        local_count = 0;
        local_total_alloc_bytes = 0;
    }

    void flush_to_owner() noexcept;
};

namespace {

constexpr std::size_t kMaxAllocatorSlots = 64;

std::array<std::atomic<SlabAllocator*>, kMaxAllocatorSlots> g_alloc_slots{};
std::array<std::atomic<std::uint64_t>, kMaxAllocatorSlots> g_alloc_gens{};
std::atomic<std::uint32_t> g_next_shard{0};

void* vm_alloc(std::size_t bytes) noexcept {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void* mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return mem == MAP_FAILED ? nullptr : mem;
#endif
}

void* vm_alloc_watch(std::size_t bytes, bool& out_watch) noexcept {
#if defined(_WIN32)
    void* mem = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE | MEM_WRITE_WATCH,
                             PAGE_READWRITE);
    if (mem != nullptr) {
        out_watch = true;
        return mem;
    }
    out_watch = false;
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    out_watch = false;
    return vm_alloc(bytes);
#endif
}

void vm_free(void* ptr, std::size_t bytes) noexcept {
#if defined(_WIN32)
    (void)bytes;
    VirtualFree(ptr, 0, MEM_RELEASE);
#else
    munmap(ptr, bytes);
#endif
}

bool is_leaf_descriptor(const TypeDescriptor* desc) noexcept {
    return desc != nullptr && desc->is_leaf;
}

void vm_advise_hugepage(void* ptr, std::size_t bytes) noexcept {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    if (bytes >= SlabAllocator::kMaxSlabSize) {
        (void)madvise(ptr, bytes, MADV_HUGEPAGE);
    }
#else
    (void)ptr;
    (void)bytes;
#endif
}

bool vm_mark_dontfork(void* ptr, std::size_t bytes) noexcept {
#if defined(__linux__) && defined(MADV_DONTFORK)
    return madvise(ptr, bytes, MADV_DONTFORK) == 0;
#elif defined(__APPLE__)
    return vm_inherit(mach_task_self(),
                      reinterpret_cast<vm_address_t>(ptr),
                      static_cast<vm_size_t>(bytes),
                      VM_INHERIT_NONE) == KERN_SUCCESS;
#else
    (void)ptr;
    (void)bytes;
    return false;
#endif
}

#if defined(_WIN32)
INIT_ONCE g_tlab_key_once = INIT_ONCE_STATIC_INIT;
DWORD g_tlab_tls_idx = TLS_OUT_OF_INDEXES;
DWORD g_tlab_fls_idx = FLS_OUT_OF_INDEXES;
std::atomic<bool> g_tlab_key_ready{false};

void tlab_thread_exit(void* ptr) noexcept {
    if (g_tlab_key_ready.load(std::memory_order_acquire)) {
        TlsSetValue(g_tlab_tls_idx, nullptr);
    }
    auto* tlab = static_cast<ThreadSlabCache*>(ptr);
    if (tlab != nullptr) {
        tlab->flush_to_owner();
        delete tlab;
    }
}

VOID WINAPI win_tlab_fls_exit(PVOID ptr) {
    tlab_thread_exit(ptr);
}

BOOL CALLBACK init_tlab_key_cb(PINIT_ONCE, PVOID, PVOID*) {
    g_tlab_tls_idx = TlsAlloc();
    g_tlab_fls_idx = FlsAlloc(&win_tlab_fls_exit);
    if (g_tlab_tls_idx != TLS_OUT_OF_INDEXES && g_tlab_fls_idx != FLS_OUT_OF_INDEXES) {
        g_tlab_key_ready.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}

[[gnu::noinline]] ThreadSlabCache* create_tlab_slow() noexcept {
    InitOnceExecuteOnce(&g_tlab_key_once, &init_tlab_key_cb, nullptr, nullptr);
    if (!g_tlab_key_ready.load(std::memory_order_acquire)) {
        return nullptr;
    }
    if (auto* existing = static_cast<ThreadSlabCache*>(TlsGetValue(g_tlab_tls_idx))) {
        return existing;
    }
    auto* tlab = new (std::nothrow) ThreadSlabCache{};
    if (tlab == nullptr) {
        return nullptr;
    }
    tlab->shard_idx = g_next_shard.fetch_add(1, std::memory_order_relaxed);
    TlsSetValue(g_tlab_tls_idx, tlab);
    FlsSetValue(g_tlab_fls_idx, tlab);
    return tlab;
}

inline ThreadSlabCache* get_tlab_if_exists() noexcept {
    if (!g_tlab_key_ready.load(std::memory_order_acquire)) {
        return nullptr;
    }
    return static_cast<ThreadSlabCache*>(TlsGetValue(g_tlab_tls_idx));
}
#else
pthread_once_t g_tlab_key_once = PTHREAD_ONCE_INIT;
pthread_key_t g_tlab_key{};
std::atomic<bool> g_tlab_key_ready{false};

#if !defined(__APPLE__)
// Trivial POD thread_local pointer compiles to 3-instruction ELF local-exec TLS
// with zero __tls_guard overhead. Cleanup still runs via pthread_key_t destructor.
thread_local ThreadSlabCache* t_tlab_ptr = nullptr;
#endif

void tlab_thread_exit(void* ptr) noexcept {
    unregister_current_thread_stack();
#if !defined(__APPLE__)
    t_tlab_ptr = nullptr;
#endif
    auto* tlab = static_cast<ThreadSlabCache*>(ptr);
    if (tlab != nullptr) {
        tlab->flush_to_owner();
        delete tlab;
    }
}

void init_tlab_key() noexcept {
    if (pthread_key_create(&g_tlab_key, tlab_thread_exit) == 0) {
        g_tlab_key_ready.store(true, std::memory_order_release);
    }
}

[[gnu::noinline]] ThreadSlabCache* create_tlab_slow() noexcept {
    pthread_once(&g_tlab_key_once, init_tlab_key);
    if (!g_tlab_key_ready.load(std::memory_order_acquire)) {
        return nullptr;
    }
    if (auto* existing = static_cast<ThreadSlabCache*>(pthread_getspecific(g_tlab_key))) {
#if !defined(__APPLE__)
        t_tlab_ptr = existing;
#endif
        return existing;
    }
    auto* tlab = new (std::nothrow) ThreadSlabCache{};
    if (tlab == nullptr) {
        return nullptr;
    }
    tlab->shard_idx = g_next_shard.fetch_add(1, std::memory_order_relaxed);
    pthread_setspecific(g_tlab_key, tlab);
#if !defined(__APPLE__)
    t_tlab_ptr = tlab;
#endif
    register_current_thread_stack();
    return tlab;
}

inline ThreadSlabCache* get_tlab_if_exists() noexcept {
#if !defined(__APPLE__)
    return t_tlab_ptr;
#else
    if (!g_tlab_key_ready.load(std::memory_order_acquire)) {
        return nullptr;
    }
    return static_cast<ThreadSlabCache*>(pthread_getspecific(g_tlab_key));
#endif
}
#endif

inline ThreadSlabCache* get_tlab() noexcept {
    if (auto* tlab = get_tlab_if_exists(); tlab != nullptr) {
        return tlab;
    }
    return create_tlab_slow();
}

void destroy_current_thread_tlab() noexcept {
#if defined(_WIN32)
    if (!g_tlab_key_ready.load(std::memory_order_acquire)) {
        return;
    }
    auto* tlab = static_cast<ThreadSlabCache*>(TlsGetValue(g_tlab_tls_idx));
    if (tlab == nullptr) {
        return;
    }
    TlsSetValue(g_tlab_tls_idx, nullptr);
    FlsSetValue(g_tlab_fls_idx, nullptr);
    tlab->flush_to_owner();
    delete tlab;
#else
    unregister_current_thread_stack();
    auto* tlab = get_tlab_if_exists();
    if (tlab == nullptr) {
        return;
    }
    if (g_tlab_key_ready.load(std::memory_order_acquire)) {
        pthread_setspecific(g_tlab_key, nullptr);
    }
#if !defined(__APPLE__)
    t_tlab_ptr = nullptr;
#endif
    tlab->flush_to_owner();
    delete tlab;
#endif
}

struct TlabProcessExitGuard {
    ~TlabProcessExitGuard() noexcept {
        destroy_current_thread_tlab();
    }
};

// Constructed before main(), so ~TlabProcessExitGuard() runs after
// Collector::~Collector() and SlabAllocator::~SlabAllocator(), releasing the
// main thread's ThreadSlabCache on normal process exit.
TlabProcessExitGuard g_tlab_exit_guard{};

std::uint32_t register_allocator(SlabAllocator* self, std::uint64_t& out_gen) noexcept {
    for (std::uint32_t i = 0; i < kMaxAllocatorSlots; ++i) {
        SlabAllocator* expected = nullptr;
        if (g_alloc_slots[i].compare_exchange_strong(expected, self,
                                                     std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
            out_gen = g_alloc_gens[i].fetch_add(1, std::memory_order_acq_rel) + 1;
            return i;
        }
    }
    out_gen = 0;
    return SlabAllocator::kInvalidSlot;
}

void unregister_allocator(std::uint32_t slot_idx, SlabAllocator* self) noexcept {
    if (slot_idx >= kMaxAllocatorSlots) {
        return;
    }
    SlabAllocator* expected = self;
    if (g_alloc_slots[slot_idx].compare_exchange_strong(expected, nullptr,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_relaxed)) {
        g_alloc_gens[slot_idx].fetch_add(1, std::memory_order_release);
    }
}

std::size_t get_page_size() noexcept {
    static const std::size_t kPageSize = []() noexcept {
#if defined(_WIN32)
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        return info.dwPageSize > 0 ? static_cast<std::size_t>(info.dwPageSize) : std::size_t{4096};
#else
        const long ps = sysconf(_SC_PAGESIZE);
        return ps > 0 ? static_cast<std::size_t>(ps) : std::size_t{4096};
#endif
    }();
    return kPageSize;
}

std::size_t align_up(std::size_t value, std::size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

std::uint16_t count_batch_slots(AllocHeader* head) noexcept {
    std::uint16_t n = 0;
    for (AllocHeader* c = head; c != nullptr; c = c->free_next) {
        ++n;
    }
    return n;
}

}  // namespace

void ThreadSlabCache::flush_to_owner() noexcept {
    if (owner == nullptr || owner_slot >= kMaxAllocatorSlots) {
        reset_local();
        return;
    }
    const bool still_alive =
        g_alloc_slots[owner_slot].load(std::memory_order_acquire) == owner &&
        g_alloc_gens[owner_slot].load(std::memory_order_acquire) == owner_gen;
    if (still_alive) {
        owner->detach_tlab(this);
        return;
    }
    reset_local();
}

SlabAllocator::SlabAllocator() noexcept {
    slot_idx_ = register_allocator(this, generation_);
}

SlabAllocator::~SlabAllocator() noexcept {
    if (auto* tlab = get_tlab_if_exists();
        tlab != nullptr && tlab->owner == this && tlab->owner_gen == generation_) {
        detach_tlab(tlab);
    }
    unregister_allocator(slot_idx_, this);

    SlabChunk* chunk = chunks_.take_all();
    while (chunk != nullptr) {
        SlabChunk* next = chunk->next;
        const std::size_t size = chunk->size;
        vm_free(chunk, size);
        chunk = next;
    }
}

SlabAllocator::DirectStatSlot* SlabAllocator::claim_stat_slot() noexcept {
    for (auto& slot : direct_stats_) {
        bool expected = false;
        if (slot.claimed.compare_exchange_strong(expected, true,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
            return &slot;
        }
    }
    return nullptr;
}

void SlabAllocator::release_stat_slot(DirectStatSlot* slot,
                                      std::int64_t bytes,
                                      std::int64_t count,
                                      std::uint64_t total_alloc_bytes) noexcept {
    if (slot == nullptr) {
        return;
    }
    if (bytes != 0) {
        overflow_stripe_.bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    if (count != 0) {
        overflow_stripe_.count.fetch_add(count, std::memory_order_relaxed);
    }
    if (total_alloc_bytes != 0) {
        overflow_stripe_.total_alloc_bytes.fetch_add(total_alloc_bytes, std::memory_order_relaxed);
    }
    slot->bytes.store(0, std::memory_order_relaxed);
    slot->count.store(0, std::memory_order_relaxed);
    slot->total_alloc_bytes.store(0, std::memory_order_relaxed);
    slot->claimed.store(false, std::memory_order_release);
}

void SlabAllocator::bind_tlab(ThreadSlabCache* tlab) noexcept {
    if (tlab == nullptr || slot_idx_ == kInvalidSlot) {
        return;
    }
    if (tlab->owner == this && tlab->owner_gen == generation_) {
        return;
    }
    tlab->flush_to_owner();
    tlab->owner = this;
    tlab->owner_slot = slot_idx_;
    tlab->owner_gen = generation_;
    tlab->stat_slot = claim_stat_slot();
    tlab->local_bytes = 0;
    tlab->local_count = 0;
    tlab->local_total_alloc_bytes = 0;
}

void SlabAllocator::detach_tlab(ThreadSlabCache* tlab) noexcept {
    if (tlab == nullptr || tlab->owner != this || tlab->owner_gen != generation_) {
        return;
    }
    for (std::size_t sc = 0; sc < kTotalSmallClasses; ++sc) {
        AllocHeader* head = tlab->heads[sc];
        if (head != nullptr) {
            head->batch_next = nullptr;
            central_batches_[sc].push(head);
            tlab->heads[sc] = nullptr;
            tlab->counts[sc] = 0;
        }
    }
    release_stat_slot(tlab->stat_slot, tlab->local_bytes, tlab->local_count,
                      tlab->local_total_alloc_bytes);
    tlab->reset_local();
}

void SlabAllocator::flush_thread_cache() noexcept {
    ThreadSlabCache* tlab = get_tlab_if_exists();
    if (tlab == nullptr || tlab->owner != this || tlab->owner_gen != generation_) {
        return;
    }
    for (std::size_t sc = 0; sc < kTotalSmallClasses; ++sc) {
        AllocHeader* head = tlab->heads[sc];
        if (head != nullptr) {
            head->batch_next = nullptr;
            central_batches_[sc].push(head);
            tlab->heads[sc] = nullptr;
            tlab->counts[sc] = 0;
        }
    }
}

std::size_t SlabAllocator::bytes_allocated() const noexcept {
    std::int64_t total = overflow_stripe_.bytes.load(std::memory_order_relaxed);
    for (const auto& s : direct_stats_) {
        total += s.bytes.load(std::memory_order_relaxed);
    }
    return total > 0 ? static_cast<std::size_t>(total) : 0;
}

std::size_t SlabAllocator::alloc_count() const noexcept {
    std::int64_t total = overflow_stripe_.count.load(std::memory_order_relaxed);
    for (const auto& s : direct_stats_) {
        total += s.count.load(std::memory_order_relaxed);
    }
    return total > 0 ? static_cast<std::size_t>(total) : 0;
}

std::uint64_t SlabAllocator::total_bytes_allocated() const noexcept {
    std::uint64_t total = overflow_stripe_.total_alloc_bytes.load(std::memory_order_relaxed);
    for (const auto& s : direct_stats_) {
        total += s.total_alloc_bytes.load(std::memory_order_relaxed);
    }
    return total;
}

std::size_t SlabAllocator::effective_alignment(std::size_t alignment) noexcept {
    std::size_t eff = std::max(alignment, alignof(std::max_align_t));
    // Ensure power-of-two alignment.
    if ((eff & (eff - 1)) != 0) {
        std::size_t p = 1;
        while (p < eff) p <<= 1;
        eff = p;
    }
    return eff;
}

std::size_t SlabAllocator::total_required_bytes(std::size_t size,
                                                std::size_t alignment) noexcept {
    const std::size_t eff_align = effective_alignment(alignment);
    return sizeof(AllocHeader) + sizeof(AllocHeader*) + (eff_align - 1) + size;
}

std::uint8_t SlabAllocator::select_size_class(std::size_t required) noexcept {
    for (std::uint8_t i = 0; i < kNumSizeClasses; ++i) {
        if (required <= kClassSizes[i]) {
            return i;
        }
    }
    return kLargeClass;
}

std::size_t SlabAllocator::round_up_page(std::size_t bytes) noexcept {
    return align_up(bytes, get_page_size());
}

void SlabAllocator::record_vm_bounds(void* ptr, std::size_t bytes) noexcept {
    if (ptr == nullptr || bytes == 0) {
        return;
    }
    const auto lo = reinterpret_cast<std::uintptr_t>(ptr);
    const auto hi = lo + bytes;

    std::uintptr_t cur_min = min_vm_addr_.load(std::memory_order_relaxed);
    while (lo < cur_min &&
           !min_vm_addr_.compare_exchange_weak(cur_min, lo,
                                               std::memory_order_release,
                                               std::memory_order_relaxed)) {
    }
    std::uintptr_t cur_max = max_vm_addr_.load(std::memory_order_relaxed);
    while (hi > cur_max &&
           !max_vm_addr_.compare_exchange_weak(cur_max, hi,
                                               std::memory_order_release,
                                               std::memory_order_relaxed)) {
    }
}

AllocHeader* SlabAllocator::refill_class_batch(std::uint8_t size_class,
                                               std::uint16_t& out_count) noexcept {
    const bool leaf_pool = (size_class >= kNumSizeClasses);
    const std::uint8_t base_sc = base_size_class(size_class);
    const std::size_t slot_size = kClassSizes[base_sc];
    const std::size_t batch_cap = kTlabBatchSizes[base_sc];
    // Adaptive geometric ramp per size class: zero RSS bloat on small heaps,
    // up to 8x fewer VMAs and huge-page backing on large resident heaps.
    const std::uint32_t slab_idx = slabs_per_class_[size_class].fetch_add(1, std::memory_order_relaxed);
    std::size_t target_slab = kMinSlabSize;
    if (slab_idx >= 8u) {
        target_slab = kMaxSlabSize;
    } else if (slab_idx >= 4u) {
        target_slab = kMinSlabSize * 4;
    } else if (slab_idx >= 2u) {
        target_slab = kMinSlabSize * 2;
    }
    const std::size_t slab_bytes = round_up_page(std::max(target_slab, slot_size * 4));

    bool has_ww = false;
    void* mem = leaf_pool ? vm_alloc(slab_bytes) : vm_alloc_watch(slab_bytes, has_ww);
    if (mem == nullptr) {
        out_count = 0;
        return nullptr;
    }
    record_vm_bounds(mem, slab_bytes);
    vm_advise_hugepage(mem, slab_bytes);
    slab_chunk_count_.fetch_add(1, std::memory_order_relaxed);

    const std::size_t header_end = align_up(sizeof(SlabChunk), alignof(AllocHeader));
    auto* cur = static_cast<std::byte*>(mem) + header_end;
    auto* end = static_cast<std::byte*>(mem) + slab_bytes;
    const auto slot_shift = static_cast<std::uint8_t>(base_sc + 7);
    const std::size_t avail_bytes = slab_bytes > header_end ? (slab_bytes - header_end) : 0;

    auto* chunk = new (mem) SlabChunk{};
    chunk->next = nullptr;
    chunk->size = slab_bytes;
    chunk->slots_start = reinterpret_cast<std::uintptr_t>(cur);
    chunk->slot_size = static_cast<std::uint32_t>(slot_size);
    chunk->slot_count = static_cast<std::uint32_t>(avail_bytes >> slot_shift);
    chunk->slot_shift = slot_shift;
    chunk->write_watch = has_ww;
    chunk->is_leaf_slab = leaf_pool;
    chunks_.push(chunk);

    AllocHeader* first_batch = nullptr;
    std::uint16_t first_count = 0;

    AllocHeader* extra_head = nullptr;
    AllocHeader* extra_tail = nullptr;

    while (cur + slot_size <= end) {
        AllocHeader* bhead = nullptr;
        std::uint16_t bcount = 0;
        while (bcount < batch_cap && cur + slot_size <= end) {
            auto* slot = reinterpret_cast<AllocHeader*>(cur);
            slot->free_next = bhead;
            slot->batch_next = nullptr;
            bhead = slot;
            ++bcount;
            cur += slot_size;
        }
        if (first_batch == nullptr) {
            first_batch = bhead;
            first_count = bcount;
        } else {
            bhead->batch_next = extra_head;
            extra_head = bhead;
            if (extra_tail == nullptr) {
                extra_tail = bhead;
            }
        }
    }

    if (extra_head != nullptr) {
        central_batches_[size_class].push_list(extra_head, extra_tail);
    }
    out_count = first_count;
    return first_batch;
}

[[gnu::noinline]] AllocHeader* SlabAllocator::pop_small_slot_slow(ThreadSlabCache* tlab,
                                                                   std::uint8_t size_class) noexcept {
    bind_tlab(tlab);

    const bool bound = (tlab != nullptr && slot_idx_ != kInvalidSlot &&
                        tlab->owner == this && tlab->owner_gen == generation_);
    if (bound && tlab->heads[size_class] != nullptr) {
        AllocHeader* slot = tlab->heads[size_class];
        tlab->heads[size_class] = slot->free_next;
        --tlab->counts[size_class];
        return slot;
    }

    // Refill path: transfer an entire batch from the central Treiber stack in 1 CAS,
    // or mmap a fresh slab partitioned into batches.
    AllocHeader* batch = central_batches_[size_class].pop();
    std::uint16_t bcount = 0;
    if (batch != nullptr) {
        batch->batch_next = nullptr;
        bcount = count_batch_slots(batch);
    } else {
        batch = refill_class_batch(size_class, bcount);
    }

    if (batch == nullptr) {
        return nullptr;
    }

    AllocHeader* slot = batch;
    AllocHeader* remainder = batch->free_next;
    const std::uint16_t rem_count = bcount > 0 ? static_cast<std::uint16_t>(bcount - 1) : 0;

    if (bound) {
        tlab->heads[size_class] = remainder;
        tlab->counts[size_class] = rem_count;
    } else if (remainder != nullptr) {
        remainder->batch_next = nullptr;
        central_batches_[size_class].push(remainder);
    }
    return slot;
}

[[gnu::noinline]] void SlabAllocator::push_small_slot_slow(ThreadSlabCache* tlab,
                                                           std::uint8_t size_class,
                                                           AllocHeader* hdr) noexcept {
    if (slot_idx_ == kInvalidSlot || tlab == nullptr) {
        hdr->free_next = nullptr;
        hdr->batch_next = nullptr;
        central_batches_[size_class].push(hdr);
        return;
    }

    bind_tlab(tlab);

    hdr->free_next = tlab->heads[size_class];
    tlab->heads[size_class] = hdr;
    const std::uint16_t new_count = static_cast<std::uint16_t>(tlab->counts[size_class] + 1);
    tlab->counts[size_class] = new_count;

    // Spill one batch back to central transfer cache when TLAB hits 2x batch capacity.
    const std::uint16_t batch_cap =
        static_cast<std::uint16_t>(kTlabBatchSizes[base_size_class(size_class)]);
    if (new_count >= static_cast<std::uint16_t>(batch_cap * 2)) {
        AllocHeader* spill_head = tlab->heads[size_class];
        AllocHeader* tail = spill_head;
        for (std::uint16_t i = 1; i < batch_cap && tail->free_next != nullptr; ++i) {
            tail = tail->free_next;
        }
        tlab->heads[size_class] = tail->free_next;
        tail->free_next = nullptr;
        tlab->counts[size_class] = static_cast<std::uint16_t>(new_count - batch_cap);
        spill_head->batch_next = nullptr;
        central_batches_[size_class].push(spill_head);
    }
}

AllocHeader* SlabAllocator::allocate(std::size_t size,
                                     std::size_t alignment,
                                     const TypeDescriptor* desc,
                                     std::uint32_t* out_shard) noexcept {
    const std::size_t eff_align = effective_alignment(alignment);
    const std::size_t required = total_required_bytes(size, eff_align);
    std::uint8_t size_class = select_size_class(required);
    if (size_class < kNumSizeClasses && is_leaf_descriptor(desc)) {
        size_class = static_cast<std::uint8_t>(size_class + kNumSizeClasses);
    }

    // Single TLS lookup per allocation (eliminates multiple emutls calls on macOS).
    ThreadSlabCache* tlab = get_tlab();
    if (out_shard != nullptr) {
        *out_shard = (tlab != nullptr ? tlab->shard_idx : 0u) & ~kAllocSlowPathFlag;
    }

    void* block = nullptr;
    std::size_t block_size = 0;
    bool hit_slow_path = false;
    bool large_write_watch = false;

    if (size_class < kTotalSmallClasses) {
        block_size = kClassSizes[base_size_class(size_class)];
        if (tlab != nullptr && tlab->owner == this && tlab->owner_gen == generation_) {
            AllocHeader* slot = tlab->heads[size_class];
            if (slot != nullptr) {
                tlab->heads[size_class] = slot->free_next;
                --tlab->counts[size_class];
                block = slot;
            }
        }
        if (block == nullptr) {
            hit_slow_path = true;
            block = pop_small_slot_slow(tlab, size_class);
        }
    } else {
        hit_slow_path = true;
        block_size = round_up_page(required);
#if defined(_WIN32)
        if (!is_leaf_descriptor(desc)) {
            block = vm_alloc_watch(block_size, large_write_watch);
        } else {
            block = vm_alloc(block_size);
        }
#else
        block = vm_alloc(block_size);
#endif
        if (block != nullptr) {
            record_vm_bounds(block, block_size);
            vm_advise_hugepage(block, block_size);
        }
    }

    if (block == nullptr) {
        return nullptr;
    }

    const auto base = reinterpret_cast<std::uintptr_t>(block);
    const auto payload_start = align_up(base + sizeof(AllocHeader) + sizeof(AllocHeader*), eff_align);
    assert(payload_start + size <= base + block_size);

    void* payload = reinterpret_cast<void*>(payload_start);
    if (size > 0) {
        std::memset(payload, 0, size);
    }

    std::uint8_t final_size_class = size_class;
    if (large_write_watch) {
        final_size_class = kLargeWriteWatchClass;
    } else if (size_class >= kTotalSmallClasses &&
               is_leaf_descriptor(desc) &&
               block_size >= kDontForkMinBlockBytes) {
        const std::size_t ps = get_page_size();
        const std::uintptr_t df_start = align_up(payload_start, ps);
        const std::uintptr_t block_end = base + block_size;
        if (block_end > df_start && (block_end - df_start) >= ps) {
            const std::size_t df_len = block_end - df_start;
            if (vm_mark_dontfork(reinterpret_cast<void*>(df_start), df_len)) {
                final_size_class = kLargeDontForkClass;
                dontfork_bytes_.fetch_add(df_len, std::memory_order_relaxed);
            }
        }
    }

    auto* hdr = static_cast<AllocHeader*>(block);
    hdr->magic = AllocHeader::kMagic;
    hdr->desc = desc;
    hdr->payload = payload;
    hdr->payload_size = size;
    hdr->block_size = block_size;
    hdr->size_class = final_size_class;
    // Relaxed: published to the collector with acq_rel via intake_shards_.push().
    hdr->state.store(static_cast<std::uint8_t>(AllocState::Active), std::memory_order_relaxed);
    hdr->reserved_flags = 0;
    hdr->birth_cycle = 0;
    hdr->intake_next = nullptr;
    hdr->delete_next = nullptr;
    hdr->track_next = nullptr;
    hdr->track_prev = nullptr;
    // Note: intentionally do not overwrite hdr->free_next or hdr->batch_next
    // while they may be transiently observed by a concurrent TreiberStack::pop().

    // Store back-pointer immediately before payload for O(1) lookup (supports over-alignment).
    auto** back_ptr = reinterpret_cast<AllocHeader**>(payload_start - sizeof(AllocHeader*));
    *back_ptr = hdr;

    if (tlab != nullptr && tlab->owner == this && tlab->owner_gen == generation_ &&
        tlab->stat_slot != nullptr) {
        tlab->local_bytes += static_cast<std::int64_t>(block_size);
        tlab->local_count += 1;
        tlab->local_total_alloc_bytes += static_cast<std::uint64_t>(block_size);
        tlab->stat_slot->bytes.store(tlab->local_bytes, std::memory_order_relaxed);
        tlab->stat_slot->count.store(tlab->local_count, std::memory_order_relaxed);
        if (hit_slow_path) {
            tlab->stat_slot->total_alloc_bytes.store(tlab->local_total_alloc_bytes,
                                                     std::memory_order_relaxed);
        }
    } else {
        overflow_stripe_.bytes.fetch_add(static_cast<std::int64_t>(block_size),
                                         std::memory_order_relaxed);
        overflow_stripe_.count.fetch_add(1, std::memory_order_relaxed);
        overflow_stripe_.total_alloc_bytes.fetch_add(static_cast<std::uint64_t>(block_size),
                                                     std::memory_order_relaxed);
    }
    if (hit_slow_path && out_shard != nullptr) {
        *out_shard |= kAllocSlowPathFlag;
    }
    return hdr;
}

void SlabAllocator::deallocate(AllocHeader* hdr) noexcept {
    if (hdr == nullptr) {
        return;
    }

    const std::size_t block_size = hdr->block_size;
    const std::uint8_t size_class = hdr->size_class;
    void* saved_payload = hdr->payload;

    if (size_class == kLargeDontForkClass && saved_payload != nullptr) {
        const std::size_t ps = get_page_size();
        const std::uintptr_t df_start = align_up(reinterpret_cast<std::uintptr_t>(saved_payload), ps);
        const std::uintptr_t block_end = reinterpret_cast<std::uintptr_t>(hdr) + block_size;
        if (block_end > df_start && (block_end - df_start) >= ps) {
            const std::size_t df_len = block_end - df_start;
            std::size_t prev = dontfork_bytes_.load(std::memory_order_relaxed);
            while (prev >= df_len &&
                   !dontfork_bytes_.compare_exchange_weak(
                       prev, prev - df_len, std::memory_order_relaxed)) {
            }
        }
    }

    // Clear magic before freeing so stale back-pointers can never masquerade as live headers.
    hdr->magic = 0;
    hdr->payload = nullptr;
    hdr->state.store(static_cast<std::uint8_t>(AllocState::Freed), std::memory_order_release);

    ThreadSlabCache* tlab = get_tlab();
    const bool bound = (tlab != nullptr && tlab->owner == this && tlab->owner_gen == generation_);
    if (bound && tlab->stat_slot != nullptr) {
        tlab->local_bytes -= static_cast<std::int64_t>(block_size);
        tlab->local_count -= 1;
        tlab->stat_slot->bytes.store(tlab->local_bytes, std::memory_order_relaxed);
        tlab->stat_slot->count.store(tlab->local_count, std::memory_order_relaxed);
    } else {
        overflow_stripe_.bytes.fetch_sub(static_cast<std::int64_t>(block_size),
                                         std::memory_order_relaxed);
        overflow_stripe_.count.fetch_sub(1, std::memory_order_relaxed);
    }

    if (size_class < kTotalSmallClasses) {
        if (bound) {
            const std::uint16_t batch_cap =
                static_cast<std::uint16_t>(kTlabBatchSizes[base_size_class(size_class)]);
            const std::uint16_t cur_count = tlab->counts[size_class];
            if (cur_count + 1 < static_cast<std::uint16_t>(batch_cap * 2)) {
                hdr->free_next = tlab->heads[size_class];
                tlab->heads[size_class] = hdr;
                tlab->counts[size_class] = static_cast<std::uint16_t>(cur_count + 1);
                return;
            }
        }
        push_small_slot_slow(tlab, size_class, hdr);
    } else {
        vm_free(hdr, block_size);
    }
}

AllocHeader* SlabAllocator::header_from_payload(void* payload) noexcept {
    if (payload == nullptr) {
        return nullptr;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(payload);
    if (addr < sizeof(AllocHeader*) + sizeof(AllocHeader)) {
        return nullptr;
    }
    auto* back_ptr = reinterpret_cast<AllocHeader* const*>(addr - sizeof(AllocHeader*));
    AllocHeader* hdr = *back_ptr;
    if (hdr == nullptr || hdr->magic != AllocHeader::kMagic) {
        return nullptr;
    }
    return hdr;
}

}  // namespace gruagach
