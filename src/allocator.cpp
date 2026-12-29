#include "gruagach/allocator.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif

namespace gruagach {

namespace {

constexpr std::size_t kMaxAllocatorSlots = 64;

std::array<std::atomic<SlabAllocator*>, kMaxAllocatorSlots> g_alloc_slots{};
std::array<std::atomic<std::uint64_t>, kMaxAllocatorSlots> g_alloc_gens{};
std::atomic<std::uint32_t> g_next_stripe{0};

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
        const long ps = sysconf(_SC_PAGESIZE);
        return ps > 0 ? static_cast<std::size_t>(ps) : std::size_t{4096};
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

struct ThreadSlabCache {
    SlabAllocator* owner = nullptr;
    std::uint32_t owner_slot = SlabAllocator::kInvalidSlot;
    std::uint64_t owner_gen = 0;
    std::uint32_t stripe_idx = 0;

    std::array<AllocHeader*, SlabAllocator::kNumSizeClasses> heads{};
    std::array<std::uint16_t, SlabAllocator::kNumSizeClasses> counts{};

    ThreadSlabCache() noexcept
        : stripe_idx(g_next_stripe.fetch_add(1, std::memory_order_relaxed) %
                     static_cast<std::uint32_t>(SlabAllocator::kNumStatStripes)) {}

    ~ThreadSlabCache() noexcept {
        flush_to_owner();
    }

    void reset_local() noexcept {
        heads.fill(nullptr);
        counts.fill(0);
        owner = nullptr;
        owner_slot = SlabAllocator::kInvalidSlot;
        owner_gen = 0;
    }

    void flush_to_owner() noexcept;
};

thread_local ThreadSlabCache t_tlab;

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
        // Publish each non-empty class back as a single central batch transfer.
        // We invoke the member through owner's public flush helper via friendless
        // direct access inside SlabAllocator::flush_thread_cache; here we simply
        // delegate via a static call below.
        owner->flush_thread_cache();
        return;
    }
    reset_local();
}

SlabAllocator::SlabAllocator() noexcept {
    slot_idx_ = register_allocator(this, generation_);
}

SlabAllocator::~SlabAllocator() noexcept {
    flush_thread_cache();
    unregister_allocator(slot_idx_, this);

    SlabChunk* chunk = chunks_.take_all();
    while (chunk != nullptr) {
        SlabChunk* next = chunk->next;
        const std::size_t size = chunk->size;
        munmap(chunk, size);
        chunk = next;
    }
}

void SlabAllocator::flush_thread_cache() noexcept {
    if (t_tlab.owner != this || t_tlab.owner_gen != generation_) {
        return;
    }
    for (std::size_t sc = 0; sc < kNumSizeClasses; ++sc) {
        AllocHeader* head = t_tlab.heads[sc];
        if (head != nullptr) {
            head->batch_next = nullptr;
            central_batches_[sc].push(head);
            t_tlab.heads[sc] = nullptr;
            t_tlab.counts[sc] = 0;
        }
    }
}

std::size_t SlabAllocator::bytes_allocated() const noexcept {
    std::int64_t total = 0;
    for (const auto& s : stat_stripes_) {
        total += s.bytes.load(std::memory_order_relaxed);
    }
    return total > 0 ? static_cast<std::size_t>(total) : 0;
}

std::size_t SlabAllocator::alloc_count() const noexcept {
    std::int64_t total = 0;
    for (const auto& s : stat_stripes_) {
        total += s.count.load(std::memory_order_relaxed);
    }
    return total > 0 ? static_cast<std::size_t>(total) : 0;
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

AllocHeader* SlabAllocator::refill_class_batch(std::uint8_t size_class,
                                               std::uint16_t& out_count) noexcept {
    const std::size_t slot_size = kClassSizes[size_class];
    const std::size_t batch_cap = kTlabBatchSizes[size_class];
    const std::size_t slab_bytes = round_up_page(std::max(kSlabSize, slot_size * 4));

    void* mem = mmap(nullptr, slab_bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        out_count = 0;
        return nullptr;
    }

    auto* chunk = new (mem) SlabChunk{};
    chunk->next = nullptr;
    chunk->size = slab_bytes;
    chunks_.push(chunk);

    const std::size_t header_end = align_up(sizeof(SlabChunk), alignof(AllocHeader));
    auto* cur = static_cast<std::byte*>(mem) + header_end;
    auto* end = static_cast<std::byte*>(mem) + slab_bytes;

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

AllocHeader* SlabAllocator::pop_small_slot(std::uint8_t size_class) noexcept {
    // Rebind thread-local cache cleanly if this thread previously used another allocator.
    if (slot_idx_ != kInvalidSlot &&
        (t_tlab.owner != this || t_tlab.owner_gen != generation_)) {
        t_tlab.flush_to_owner();
        t_tlab.owner = this;
        t_tlab.owner_slot = slot_idx_;
        t_tlab.owner_gen = generation_;
    }

    // Fast path: pure thread-local pop (zero atomics, zero CAS).
    if (slot_idx_ != kInvalidSlot && t_tlab.heads[size_class] != nullptr) {
        AllocHeader* slot = t_tlab.heads[size_class];
        t_tlab.heads[size_class] = slot->free_next;
        --t_tlab.counts[size_class];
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

    if (slot_idx_ != kInvalidSlot) {
        t_tlab.heads[size_class] = remainder;
        t_tlab.counts[size_class] = rem_count;
    } else if (remainder != nullptr) {
        remainder->batch_next = nullptr;
        central_batches_[size_class].push(remainder);
    }
    return slot;
}

void SlabAllocator::push_small_slot(std::uint8_t size_class, AllocHeader* hdr) noexcept {
    if (slot_idx_ == kInvalidSlot) {
        hdr->free_next = nullptr;
        hdr->batch_next = nullptr;
        central_batches_[size_class].push(hdr);
        return;
    }

    if (t_tlab.owner != this || t_tlab.owner_gen != generation_) {
        t_tlab.flush_to_owner();
        t_tlab.owner = this;
        t_tlab.owner_slot = slot_idx_;
        t_tlab.owner_gen = generation_;
    }

    // Fast path: pure thread-local push (zero atomics).
    hdr->free_next = t_tlab.heads[size_class];
    t_tlab.heads[size_class] = hdr;
    const std::uint16_t new_count = static_cast<std::uint16_t>(t_tlab.counts[size_class] + 1);
    t_tlab.counts[size_class] = new_count;

    // Spill one batch back to central transfer cache when TLAB hits 2x batch capacity.
    const std::uint16_t batch_cap = static_cast<std::uint16_t>(kTlabBatchSizes[size_class]);
    if (new_count >= static_cast<std::uint16_t>(batch_cap * 2)) {
        AllocHeader* spill_head = t_tlab.heads[size_class];
        AllocHeader* tail = spill_head;
        for (std::uint16_t i = 1; i < batch_cap && tail->free_next != nullptr; ++i) {
            tail = tail->free_next;
        }
        t_tlab.heads[size_class] = tail->free_next;
        tail->free_next = nullptr;
        t_tlab.counts[size_class] = static_cast<std::uint16_t>(new_count - batch_cap);
        spill_head->batch_next = nullptr;
        central_batches_[size_class].push(spill_head);
    }
}

AllocHeader* SlabAllocator::allocate(std::size_t size,
                                     std::size_t alignment,
                                     const TypeDescriptor* desc) noexcept {
    const std::size_t eff_align = effective_alignment(alignment);
    const std::size_t required = total_required_bytes(size, eff_align);
    const std::uint8_t size_class = select_size_class(required);

    void* block = nullptr;
    std::size_t block_size = 0;

    if (size_class < kNumSizeClasses) {
        block_size = kClassSizes[size_class];
        block = pop_small_slot(size_class);
    } else {
        block_size = round_up_page(required);
        void* mem = mmap(nullptr, block_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem != MAP_FAILED) {
            block = mem;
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

    auto* hdr = static_cast<AllocHeader*>(block);
    hdr->magic = AllocHeader::kMagic;
    hdr->desc = desc;
    hdr->payload = payload;
    hdr->payload_size = size;
    hdr->block_size = block_size;
    hdr->size_class = size_class;
    hdr->state.store(static_cast<std::uint8_t>(AllocState::Active), std::memory_order_release);
    hdr->intake_next = nullptr;
    hdr->delete_next = nullptr;
    hdr->track_next = nullptr;
    hdr->track_prev = nullptr;
    // Note: intentionally do not overwrite hdr->free_next or hdr->batch_next
    // while they may be transiently observed by a concurrent TreiberStack::pop().

    // Store back-pointer immediately before payload for O(1) lookup (supports over-alignment).
    auto** back_ptr = reinterpret_cast<AllocHeader**>(payload_start - sizeof(AllocHeader*));
    *back_ptr = hdr;

    auto& stripe = stat_stripes_[t_tlab.stripe_idx];
    stripe.bytes.fetch_add(static_cast<std::int64_t>(block_size), std::memory_order_relaxed);
    stripe.count.fetch_add(1, std::memory_order_relaxed);
    return hdr;
}

void SlabAllocator::deallocate(AllocHeader* hdr) noexcept {
    if (hdr == nullptr) {
        return;
    }

    const std::size_t block_size = hdr->block_size;
    const std::uint8_t size_class = hdr->size_class;

    // Clear magic before freeing so stale back-pointers can never masquerade as live headers.
    hdr->magic = 0;
    hdr->payload = nullptr;
    hdr->state.store(static_cast<std::uint8_t>(AllocState::Freed), std::memory_order_release);

    auto& stripe = stat_stripes_[t_tlab.stripe_idx];
    stripe.bytes.fetch_sub(static_cast<std::int64_t>(block_size), std::memory_order_relaxed);
    stripe.count.fetch_sub(1, std::memory_order_relaxed);

    if (size_class < kNumSizeClasses) {
        push_small_slot(size_class, hdr);
    } else {
        munmap(hdr, block_size);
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
