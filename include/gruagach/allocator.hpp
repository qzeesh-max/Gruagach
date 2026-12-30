#pragma once

#include "gruagach/export.hpp"
#include "gruagach/reflection.hpp"
#include "gruagach/treiber_stack.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace gruagach {

struct ThreadSlabCache;

enum class AllocState : std::uint8_t {
    Active = 0,
    Aborted = 1,
    PendingDelete = 2,
    Freed = 3,
};

struct alignas(16) AllocHeader {
    static constexpr std::uint64_t kMagic = 0x4752554147414348ULL;  // "GRUAGACH"
    static constexpr std::uint16_t kFlagPreordered = 0x0001u;
    static constexpr std::uint16_t kFlagCycleContinue = 0x0002u;
    static constexpr std::uint16_t kFlagTracked = 0x0004u;

    std::uint64_t magic = kMagic;
    const TypeDescriptor* desc = nullptr;
    void* payload = nullptr;
    std::size_t payload_size = 0;
    std::size_t block_size = 0;
    std::uint8_t size_class = 0;
    std::atomic<std::uint8_t> state{static_cast<std::uint8_t>(AllocState::Active)};
    std::uint16_t reserved_flags = 0;
    std::uint32_t birth_cycle = 0;

    // Intrusive links for lock-free stacks, TLAB batch lists, and coordinator live list.
    AllocHeader* intake_next = nullptr;
    AllocHeader* delete_next = nullptr;
    AllocHeader* free_next = nullptr;
    AllocHeader* batch_next = nullptr;
    AllocHeader* track_next = nullptr;
    AllocHeader* track_prev = nullptr;
};

static_assert(sizeof(AllocHeader) == 96, "AllocHeader must fit in 96 bytes without growth");

struct SlabChunk {
    SlabChunk* next = nullptr;
    std::size_t size = 0;
    std::uintptr_t slots_start = 0;
    std::uint32_t slot_size = 0;
    std::uint32_t slot_count = 0;
    std::uint8_t slot_shift = 0;
    bool write_watch = false;
    bool is_leaf_slab = false;
};

// Lock-free mmap-backed slab allocator with per-thread slab caches (TLABs),
// central batch-transfer Treiber stacks, and exclusive per-thread stat slots.
// Fast-path small allocations and frees execute zero RMW atomics and zero locks.
class GRUAGACH_API SlabAllocator {
public:
    static constexpr std::size_t kNumSizeClasses = 8;
    // Separate zero-pointer (leaf/noscan) small slabs on all platforms so leaf
    // objects skip BFS worklist pushes, card-table scans, and MEM_WRITE_WATCH.
    static constexpr std::size_t kTotalSmallClasses = kNumSizeClasses * 2;
    static constexpr std::uint8_t kLargeClass = static_cast<std::uint8_t>(kTotalSmallClasses);
    static constexpr std::uint8_t kLargeDontForkClass = static_cast<std::uint8_t>(kTotalSmallClasses + 1);
    static constexpr std::uint8_t kLargeWriteWatchClass = static_cast<std::uint8_t>(kTotalSmallClasses + 2);
    static constexpr bool is_small_class(std::uint8_t sc) noexcept {
        return sc < kTotalSmallClasses;
    }
    static constexpr std::uint8_t base_size_class(std::uint8_t sc) noexcept {
        return sc < kNumSizeClasses ? sc : static_cast<std::uint8_t>(sc - kNumSizeClasses);
    }
    static constexpr std::size_t kMinSlabSize = 256 * 1024;
    static constexpr std::size_t kSlabSize = kMinSlabSize;
    static constexpr std::size_t kMaxSlabSize = 2 * 1024 * 1024;
    static constexpr std::size_t kDontForkMinBlockBytes = 64 * 1024;
    static constexpr std::size_t kNumDirectStatSlots = 64;
    static constexpr std::uint32_t kInvalidSlot = ~std::uint32_t{0};
    static constexpr std::uint32_t kAllocSlowPathFlag = 0x80000000u;

    static constexpr std::array<std::size_t, kNumSizeClasses> kClassSizes = {
        128, 256, 512, 1024, 2048, 4096, 8192, 16384,
    };
    static constexpr std::array<std::size_t, kNumSizeClasses> kTlabBatchSizes = {
        64, 64, 32, 32, 16, 16, 8, 8,
    };

    struct alignas(64) DirectStatSlot {
        std::atomic<std::int64_t> bytes{0};
        std::atomic<std::int64_t> count{0};
        std::atomic<std::uint64_t> total_alloc_bytes{0};
        std::atomic<bool> claimed{false};
    };
    static_assert(sizeof(DirectStatSlot) == 64, "DirectStatSlot must fit in one cache line");

    struct alignas(64) StatStripe {
        std::atomic<std::int64_t> bytes{0};
        std::atomic<std::int64_t> count{0};
        std::atomic<std::uint64_t> total_alloc_bytes{0};
    };

    SlabAllocator() noexcept;
    ~SlabAllocator() noexcept;

    SlabAllocator(const SlabAllocator&) = delete;
    SlabAllocator& operator=(const SlabAllocator&) = delete;

    AllocHeader* allocate(std::size_t size,
                          std::size_t alignment,
                          const TypeDescriptor* desc,
                          std::uint32_t* out_shard = nullptr) noexcept;

    void deallocate(AllocHeader* hdr) noexcept;

    // Returns all free slots cached in the calling thread's TLAB back to
    // central batch lists so other threads can reuse them immediately.
    void flush_thread_cache() noexcept;

    static AllocHeader* header_from_payload(void* payload) noexcept;

    std::size_t bytes_allocated() const noexcept;
    std::size_t alloc_count() const noexcept;
    std::uint64_t total_bytes_allocated() const noexcept;
    std::size_t dontfork_bytes() const noexcept {
        return dontfork_bytes_.load(std::memory_order_relaxed);
    }
    std::size_t slab_chunk_count() const noexcept {
        return slab_chunk_count_.load(std::memory_order_relaxed);
    }
    const SlabChunk* slab_chunks_head() const noexcept {
        return chunks_.peek_acquire();
    }
    std::uintptr_t min_vm_addr() const noexcept {
        return min_vm_addr_.load(std::memory_order_acquire);
    }
    std::uintptr_t max_vm_addr() const noexcept {
        return max_vm_addr_.load(std::memory_order_acquire);
    }

private:
    friend struct ThreadSlabCache;

    static std::size_t effective_alignment(std::size_t alignment) noexcept;
    static std::size_t total_required_bytes(std::size_t size, std::size_t alignment) noexcept;
    static std::uint8_t select_size_class(std::size_t required) noexcept;
    static std::size_t round_up_page(std::size_t bytes) noexcept;

    DirectStatSlot* claim_stat_slot() noexcept;
    void release_stat_slot(DirectStatSlot* slot,
                           std::int64_t bytes,
                           std::int64_t count,
                           std::uint64_t total_alloc_bytes) noexcept;
    void bind_tlab(ThreadSlabCache* tlab) noexcept;
    void detach_tlab(ThreadSlabCache* tlab) noexcept;

    AllocHeader* refill_class_batch(std::uint8_t size_class, std::uint16_t& out_count) noexcept;
    AllocHeader* pop_small_slot_slow(ThreadSlabCache* tlab, std::uint8_t size_class) noexcept;
    void push_small_slot_slow(ThreadSlabCache* tlab, std::uint8_t size_class, AllocHeader* hdr) noexcept;
    void record_vm_bounds(void* ptr, std::size_t bytes) noexcept;

    std::array<TreiberStack<AllocHeader, &AllocHeader::batch_next>, kTotalSmallClasses> central_batches_{};
    TreiberStack<SlabChunk, &SlabChunk::next> chunks_{};
    std::array<DirectStatSlot, kNumDirectStatSlots> direct_stats_{};
    StatStripe overflow_stripe_{};
    std::array<std::atomic<std::uint32_t>, kTotalSmallClasses> slabs_per_class_{};
    std::atomic<std::size_t> dontfork_bytes_{0};
    std::atomic<std::size_t> slab_chunk_count_{0};
    std::atomic<std::uintptr_t> min_vm_addr_{~std::uintptr_t{0}};
    std::atomic<std::uintptr_t> max_vm_addr_{0};

    std::uint32_t slot_idx_ = kInvalidSlot;
    std::uint64_t generation_ = 0;
};

}  // namespace gruagach
