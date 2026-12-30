#include "gruagach/gruagach.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

constexpr std::uint64_t kLiveCanary = 0x51A7E2B3C4D5E6F7ULL;
constexpr std::uint64_t kDeadCanary = 0xDEADDEADDEADDEADULL;

std::int64_t g_main_pid = 0;
std::atomic<std::size_t> g_destroyed{0};
std::atomic<std::size_t> g_wrong_pid{0};
std::atomic<std::size_t> g_corruptions{0};

struct MtNode {
    std::uint64_t canary = kLiveCanary;
    int worker_id = 0;
    int seq = 0;
    GC_PTR(MtNode) next;

    MtNode(int w, int s) : worker_id(w), seq(s) {}
    ~MtNode() {
        canary = kDeadCanary;
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
        g_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct VecHolder {
    std::uint64_t canary = kLiveCanary;
    GC_MANAGED std::vector<MtNode*> vec;
    ~VecHolder() {
        canary = kDeadCanary;
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
    }
};

struct LargeNonLeaf {
    std::uint64_t canary = kLiveCanary;
    std::byte pad[32 * 1024]{};
    GC_PTR(MtNode) child;
    ~LargeNonLeaf() {
        canary = kDeadCanary;
        if (gruagach::current_process_id() != g_main_pid) {
            g_wrong_pid.fetch_add(1, std::memory_order_relaxed);
        }
    }
};

void test_concurrent_tricolor_mutation(gruagach::Collector& gc) {
    constexpr int kRounds = 30;
    constexpr int kLeafCount = 10;

    gruagach::GcRoot<MtNode> root_a(GC_NEW(MtNode, 100, 0));
    gruagach::GcRoot<MtNode> root_b(GC_NEW(MtNode, 100, 1));
    gruagach::GcRoot<VecHolder> vec_holder(GC_NEW(VecHolder));
    gruagach::GcRoot<LargeNonLeaf> large_obj(GC_NEW(LargeNonLeaf));
    gruagach::GcRoot<MtNode> intake_anchor(GC_NEW(MtNode, 100, 2));

    // Seed initial chain of kLeafCount nodes attached to root_b.
    MtNode* tail_head = nullptr;
    for (int i = 0; i < kLeafCount; ++i) {
        auto* n = GC_NEW(MtNode, 200, i);
        n->next = tail_head;
        tail_head = n;
    }
    root_b->next = tail_head;
    vec_holder->vec.push_back(nullptr);
    vec_holder->vec.push_back(nullptr);

    std::atomic<bool> stop{false};
    std::atomic<int> phase{0};
    std::atomic<std::uint64_t> mut_iters{0};

    std::thread mutator([&]() {
        MtNode* moving = tail_head;
        while (!stop.load(std::memory_order_acquire)) {
            const int p = phase.fetch_add(1, std::memory_order_relaxed) % 4;
            if (p == 0) {
                // 1. Classic black-to-white GC_PTR move: B -> A, then clear B.
                root_a->next = moving;
                root_b->next = nullptr;
                vec_holder->vec[0] = nullptr;
                large_obj->child = nullptr;
            } else if (p == 1) {
                // 2. In-place GC_MANAGED std::vector slot mutation.
                vec_holder->vec[0] = moving;
                root_a->next = nullptr;
                root_b->next = nullptr;
                large_obj->child = nullptr;
            } else if (p == 2) {
                // 3. Large non-leaf (>= 32 KB, kLargeWriteWatchClass) mutation.
                large_obj->child = moving;
                vec_holder->vec[0] = nullptr;
                root_a->next = nullptr;
                root_b->next = nullptr;
            } else {
                // 4. Newly allocated object (in intake_shards_) captures moving,
                //    then old holder is cleared. Throttle wrapper allocations so
                //    unbounded spin-alloc cannot outrun async tracing on fast CPUs.
                auto* wrapper = GC_NEW(MtNode, 300, static_cast<int>(mut_iters.load()));
                wrapper->next = moving;
                intake_anchor->next = wrapper;
                large_obj->child = nullptr;
                root_a->next = nullptr;
                root_b->next = nullptr;
                vec_holder->vec[0] = nullptr;
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }

            // Re-attach back to root_b briefly after also touching vec[1] (realloc stress).
            if ((p & 1) == 0 && vec_holder->vec.size() < 64) {
                vec_holder->vec.push_back(moving);
            } else if (vec_holder->vec.size() >= 64) {
                vec_holder->vec.resize(2);
                vec_holder->vec[1] = nullptr;
            }

            // Verify every node in the moving chain is still intact (never swept prematurely!).
            int seen = 0;
            for (MtNode* c = moving; c != nullptr; c = c->next) {
                if (c->canary != kLiveCanary || c->worker_id != 200) {
                    g_corruptions.fetch_add(1, std::memory_order_relaxed);
                }
                ++seen;
            }
            if (seen != kLeafCount) {
                g_corruptions.fetch_add(1, std::memory_order_relaxed);
            }
            if (large_obj->canary != kLiveCanary || vec_holder->canary != kLiveCanary) {
                g_corruptions.fetch_add(1, std::memory_order_relaxed);
            }
            mut_iters.fetch_add(1, std::memory_order_relaxed);
        }
    });

    for (int r = 0; r < kRounds; ++r) {
        if (gc.collect_async()) {
            std::this_thread::sleep_for(std::chrono::microseconds(300));
            gc.wait_for_collection();
            gc.process_deletes();
        }
    }

    stop.store(true, std::memory_order_release);
    mutator.join();

    // Final verification that all moving nodes survived all 30 concurrent cycles.
    int final_seen = 0;
    for (MtNode* c = tail_head; c != nullptr; c = c->next) {
        CHECK(c->canary == kLiveCanary);
        CHECK(c->worker_id == 200);
        ++final_seen;
    }
    CHECK(final_seen == kLeafCount);
    CHECK(g_corruptions.load() == 0);
    CHECK(g_wrong_pid.load() == 0);

    // Clear all explicit roots and confirm full reclamation.
    tail_head = nullptr;
    root_a = nullptr;
    root_b = nullptr;
    vec_holder = nullptr;
    large_obj = nullptr;
    intake_anchor = nullptr;
    gc.wait_for_collection();
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("  test_concurrent_tricolor_mutation PASSED (mut_iters=%llu)\n",
                static_cast<unsigned long long>(mut_iters.load()));
}

}  // namespace

int main() {
    g_main_pid = gruagach::current_process_id();
    auto& gc = gruagach::Collector::instance();

    constexpr int kWorkers = 4;
    constexpr int kChainLen = 12;
    constexpr int kCycles = 25;

    std::atomic<bool> stop{false};
    std::atomic<std::size_t> total_garbage{0};
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);

    for (int w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&, w]() {
            // Keep a rooted linked chain alive purely on this worker thread's stack/registers.
            MtNode* head = nullptr;
            for (int i = 0; i < kChainLen; ++i) {
                auto* node = GC_NEW(MtNode, w, i);
                node->next = head;
                head = node;
            }

            int iter = 0;
            while (!stop.load(std::memory_order_acquire)) {
                // Allocate transient garbage nodes.
                for (int g = 0; g < 8; ++g) {
                    auto* trash = GC_NEW(MtNode, w, -1 - iter);
                    if (trash->canary != kLiveCanary) {
                        g_corruptions.fetch_add(1, std::memory_order_relaxed);
                    }
                    total_garbage.fetch_add(1, std::memory_order_relaxed);
                }

                // Verify every node in the live chain survived intact.
                int count = 0;
                for (MtNode* cur = head; cur != nullptr; cur = cur->next) {
                    if (cur->canary != kLiveCanary || cur->worker_id != w) {
                        g_corruptions.fetch_add(1, std::memory_order_relaxed);
                    }
                    ++count;
                }
                if (count != kChainLen) {
                    g_corruptions.fetch_add(1, std::memory_order_relaxed);
                }
                ++iter;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }

            // Final check before thread exit.
            for (MtNode* cur = head; cur != nullptr; cur = cur->next) {
                CHECK(cur->canary == kLiveCanary);
            }
        });
    }

    // Run alternating synchronous and async fork-based collections while workers churn.
    std::size_t total_collected = 0;
    for (int c = 0; c < kCycles; ++c) {
        std::this_thread::sleep_for(std::chrono::microseconds(2000));
        if ((c % 2) == 0) {
            auto stats = gc.collect();
            total_collected += stats.collected_objects;
        } else {
            if (gc.collect_async()) {
                gc.wait_for_collection();
                total_collected += gc.process_deletes();
            }
        }
    }

    stop.store(true, std::memory_order_release);
    for (auto& th : workers) {
        th.join();
    }

    // Final sweep after all workers have dropped their stack roots.
    gc.wait_for_collection();
    auto final_stats = gc.collect();
    total_collected += final_stats.collected_objects;

    CHECK(g_corruptions.load() == 0);
    CHECK(g_wrong_pid.load() == 0);
    CHECK(total_collected > 0);
    CHECK(g_destroyed.load() > 0);

    std::printf("test_gc_multithreaded PASSED (garbage=%zu, destroyed=%zu, live_after=%zu)\n",
                total_garbage.load(), g_destroyed.load(), gc.live_object_count());

    test_concurrent_tricolor_mutation(gc);
    return 0;
}
