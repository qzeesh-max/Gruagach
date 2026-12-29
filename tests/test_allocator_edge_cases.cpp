#include "gruagach/allocator.hpp"
#include "gruagach/collector.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

void test_all_size_classes_and_large() {
    gruagach::SlabAllocator alloc;
    const auto& desc = gruagach::untyped_descriptor();

    std::vector<gruagach::AllocHeader*> hdrs;
    const std::size_t sizes[] = {
        0, 1, 16, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 131072,
    };

    for (std::size_t sz : sizes) {
        auto* h = alloc.allocate(sz, alignof(std::max_align_t), &desc);
        CHECK(h != nullptr);
        CHECK(h->payload != nullptr);
        CHECK(h->payload_size == sz);
        CHECK(gruagach::SlabAllocator::header_from_payload(h->payload) == h);
        if (sz > 0) {
            std::memset(h->payload, 0xAB, sz);
        }
        hdrs.push_back(h);
    }

    CHECK(alloc.alloc_count() == hdrs.size());
    CHECK(alloc.bytes_allocated() > 0);

    for (auto* h : hdrs) {
        void* p = h->payload;
        const bool is_slab = h->size_class < gruagach::SlabAllocator::kNumSizeClasses;
        alloc.deallocate(h);
        // After deallocation, slab headers remain mapped with magic cleared.
        // Large mmap blocks are unmapped immediately, so only probe slab slots.
        if (is_slab) {
            CHECK(gruagach::SlabAllocator::header_from_payload(p) == nullptr);
        }
    }

    CHECK(alloc.alloc_count() == 0);
    CHECK(alloc.bytes_allocated() == 0);
}

void test_alignments_including_non_pow2() {
    gruagach::SlabAllocator alloc;
    const auto& desc = gruagach::untyped_descriptor();

    const std::size_t aligns[] = {1, 8, 16, 24, 32, 64, 128, 256, 4096};
    std::vector<gruagach::AllocHeader*> hdrs;

    for (std::size_t al : aligns) {
        auto* h = alloc.allocate(128, al, &desc);
        CHECK(h != nullptr);
        const auto addr = reinterpret_cast<std::uintptr_t>(h->payload);
        // Non-power-of-two (24) rounds up to 32.
        const std::size_t expected = (al == 24) ? 32 : (al < alignof(std::max_align_t) ? alignof(std::max_align_t) : al);
        CHECK((addr % expected) == 0);
        CHECK(gruagach::SlabAllocator::header_from_payload(h->payload) == h);
        hdrs.push_back(h);
    }

    for (auto* h : hdrs) {
        alloc.deallocate(h);
    }
    CHECK(alloc.alloc_count() == 0);
    CHECK(alloc.bytes_allocated() == 0);
}

void test_multi_slab_refill_and_reuse() {
    // Allocate enough 16 KB slots (class 7) to force multiple 256 KB slab refills,
    // then free and reallocate to verify Treiber free list reuse and clean ~SlabAllocator().
    gruagach::SlabAllocator alloc;
    const auto& desc = gruagach::untyped_descriptor();

    constexpr std::size_t kCount = 40;
    std::vector<gruagach::AllocHeader*> hdrs;
    hdrs.reserve(kCount);

    for (std::size_t i = 0; i < kCount; ++i) {
        auto* h = alloc.allocate(12000, 16, &desc);
        CHECK(h != nullptr);
        hdrs.push_back(h);
    }
    CHECK(alloc.alloc_count() == kCount);

    for (auto* h : hdrs) {
        alloc.deallocate(h);
    }
    CHECK(alloc.alloc_count() == 0);
    CHECK(alloc.bytes_allocated() == 0);

    // Reallocate from recycled free list without leaking.
    std::vector<gruagach::AllocHeader*> reused;
    for (std::size_t i = 0; i < kCount; ++i) {
        auto* h = alloc.allocate(12000, 16, &desc);
        CHECK(h != nullptr);
        reused.push_back(h);
    }
    // Intentionally leave some allocated when local `alloc` goes out of scope so
    // ~SlabAllocator() exercises multi-chunk munmap teardown.
    for (std::size_t i = 0; i < kCount / 2; ++i) {
        alloc.deallocate(reused[i]);
    }
}

void test_invalid_inputs() {
    gruagach::SlabAllocator alloc;
    alloc.deallocate(nullptr);
    CHECK(gruagach::SlabAllocator::header_from_payload(nullptr) == nullptr);
    CHECK(gruagach::SlabAllocator::header_from_payload(reinterpret_cast<void*>(std::uintptr_t{16})) == nullptr);

    auto& gc = gruagach::Collector::instance();
    gc.abort_allocation(nullptr);
    // Stack word whose preceding 8 bytes are null/non-magic.
    struct alignas(16) FakeBlock {
        gruagach::AllocHeader* fake_back = nullptr;
        int payload = 0;
    } fake{};
    gc.abort_allocation(&fake.payload);
}

void test_tlab_multithreaded_and_thread_exit() {
    gruagach::SlabAllocator alloc;
    const auto& desc = gruagach::untyped_descriptor();

    constexpr int kThreads = 8;
    constexpr int kPerThread = 200;
    std::vector<gruagach::AllocHeader*> survivor_lists[kThreads];
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            std::vector<gruagach::AllocHeader*> local;
            local.reserve(kPerThread);
            for (int i = 0; i < kPerThread; ++i) {
                auto* h = alloc.allocate((i % 2 == 0) ? 64 : 512, 16, &desc);
                CHECK(h != nullptr);
                local.push_back(h);
            }
            // Free more than 2x batch capacity to exercise central batch spill.
            for (int i = 0; i < 170; ++i) {
                alloc.deallocate(local[static_cast<std::size_t>(i)]);
            }
            // Keep remaining slots for main thread to free; thread exit triggers ~ThreadSlabCache().
            for (int i = 170; i < kPerThread; ++i) {
                survivor_lists[t].push_back(local[static_cast<std::size_t>(i)]);
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }

    CHECK(alloc.alloc_count() == static_cast<std::size_t>(kThreads * 30));

    // Allocate on main thread to draw from central batches returned by exited threads.
    std::vector<gruagach::AllocHeader*> reused;
    for (int i = 0; i < 160; ++i) {
        auto* h = alloc.allocate((i % 2 == 0) ? 64 : 512, 16, &desc);
        CHECK(h != nullptr);
        reused.push_back(h);
    }
    for (auto* h : reused) {
        alloc.deallocate(h);
    }
    for (int t = 0; t < kThreads; ++t) {
        for (auto* h : survivor_lists[t]) {
            alloc.deallocate(h);
        }
    }
    alloc.flush_thread_cache();
    CHECK(alloc.alloc_count() == 0);
    CHECK(alloc.bytes_allocated() == 0);
}

void test_tlab_rebind_and_flush() {
    gruagach::SlabAllocator alloc_a;
    gruagach::SlabAllocator alloc_b;
    const auto& desc = gruagach::untyped_descriptor();

    auto* a1 = alloc_a.allocate(64, 16, &desc);
    auto* a2 = alloc_a.allocate(256, 16, &desc);
    CHECK(a1 != nullptr && a2 != nullptr);

    // Switching to alloc_b flushes alloc_a's TLAB and rebinds TLS cleanly.
    auto* b1 = alloc_b.allocate(64, 16, &desc);
    auto* b2 = alloc_b.allocate(256, 16, &desc);
    CHECK(b1 != nullptr && b2 != nullptr);

    // Freeing back on alloc_a rebinds from alloc_b -> alloc_a cleanly.
    alloc_a.deallocate(a1);
    alloc_a.deallocate(a2);
    alloc_a.flush_thread_cache();
    CHECK(alloc_a.alloc_count() == 0);
    CHECK(alloc_a.bytes_allocated() == 0);

    alloc_b.deallocate(b1);
    alloc_b.deallocate(b2);
    alloc_b.flush_thread_cache();
    CHECK(alloc_b.alloc_count() == 0);
    CHECK(alloc_b.bytes_allocated() == 0);
}

}  // namespace

int main() {
    test_all_size_classes_and_large();
    test_alignments_including_non_pow2();
    test_multi_slab_refill_and_reuse();
    test_invalid_inputs();
    test_tlab_multithreaded_and_thread_exit();
    test_tlab_rebind_and_flush();
    std::printf("test_allocator_edge_cases PASSED\n");
    return 0;
}
