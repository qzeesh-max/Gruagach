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
    return 0;
}
