#include "gruagach/treiber_stack.hpp"

#include <atomic>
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

using gruagach::TreiberNode;
using gruagach::TreiberStack;

struct Item {
    Item* next = nullptr;
    int value = 0;
};

static void test_basic_ops() {
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

    TreiberStack<Item, &Item::next> stack;
    CHECK(stack.empty());
    CHECK(stack.pop() == nullptr);
    CHECK(stack.take_all() == nullptr);

    Item a{.value = 1};
    Item b{.value = 2};
    Item c{.value = 3};

    stack.push(&a);
    stack.push(&b);
    stack.push(&c);
    CHECK(!stack.empty());

    Item* p = stack.pop();
    CHECK(p == &c && p->value == 3);
    p = stack.pop();
    CHECK(p == &b && p->value == 2);
    p = stack.pop();
    CHECK(p == &a && p->value == 1);
    CHECK(stack.empty());
    CHECK(stack.pop() == nullptr);

    // Test push_list + take_all
    Item d{.value = 10};
    Item e{.value = 20};
    Item f{.value = 30};
    d.next = &e;
    e.next = &f;
    f.next = nullptr;

    stack.push_list(&d, &f);
    CHECK(!stack.empty());
    CHECK(stack.peek_unsafe() == &d);

    Item* all = stack.take_all();
    CHECK(stack.empty());
    int sum = 0;
    int count = 0;
    while (all != nullptr) {
        sum += all->value;
        ++count;
        all = all->next;
    }
    CHECK(count == 3 && sum == 60);
}

static void test_multithreaded_conservation() {
    constexpr int kThreads = 8;
    constexpr int kNodesPerThread = 8000;
    constexpr int kTotalNodes = kThreads * kNodesPerThread;

    std::vector<Item> pool(kTotalNodes);
    std::vector<std::atomic<int>> seen(kTotalNodes);
    for (int i = 0; i < kTotalNodes; ++i) {
        pool[i].value = i;
        seen[i].store(0, std::memory_order_relaxed);
    }

    TreiberStack<Item, &Item::next> stack;

    // Concurrent push/pop phase
    std::vector<std::thread> threads;
    std::atomic<int> popped_during_churn{0};
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            const int begin = t * kNodesPerThread;
            const int end = begin + kNodesPerThread;
            for (int i = begin; i < end; ++i) {
                stack.push(&pool[i]);
                if ((i & 1) == 0) {
                    Item* node = stack.pop();
                    if (node != nullptr) {
                        const int prev = seen[node->value].fetch_add(1, std::memory_order_relaxed);
                        CHECK(prev == 0);
                        popped_during_churn.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }

    // Drain remainder
    int drained = 0;
    while (Item* node = stack.pop()) {
        const int prev = seen[node->value].fetch_add(1, std::memory_order_relaxed);
        CHECK(prev == 0);
        ++drained;
    }

    CHECK(popped_during_churn.load() + drained == kTotalNodes);
    for (int i = 0; i < kTotalNodes; ++i) {
        CHECK(seen[i].load(std::memory_order_relaxed) == 1);
    }
    CHECK(stack.empty());

    // Push all back and verify take_all drains every single one.
    for (int i = 0; i < kTotalNodes; ++i) {
        stack.push(&pool[i]);
    }
    int taken = 0;
    for (Item* cur = stack.take_all(); cur != nullptr; cur = cur->next) {
        ++taken;
    }
    CHECK(taken == kTotalNodes);
    CHECK(stack.empty());

    // Contended push_list + take_all stress test to hit CAS retry paths.
    std::vector<std::thread> batch_threads;
    std::atomic<int> total_drained{0};
    for (int t = 0; t < kThreads; ++t) {
        batch_threads.emplace_back([&, t]() {
            const int begin = t * kNodesPerThread;
            for (int i = 0; i < kNodesPerThread; i += 4) {
                Item* n0 = &pool[begin + i];
                Item* n1 = &pool[begin + i + 1];
                Item* n2 = &pool[begin + i + 2];
                Item* n3 = &pool[begin + i + 3];
                n0->next = n1;
                n1->next = n2;
                n2->next = n3;
                n3->next = nullptr;
                stack.push_list(n0, n3);
                if ((i & 15) == 0) {
                    int local = 0;
                    for (Item* c = stack.take_all(); c != nullptr; c = c->next) {
                        ++local;
                    }
                    total_drained.fetch_add(local, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& th : batch_threads) {
        th.join();
    }
    for (Item* c = stack.take_all(); c != nullptr; c = c->next) {
        total_drained.fetch_add(1, std::memory_order_relaxed);
    }
    CHECK(total_drained.load() == kTotalNodes);
    CHECK(stack.empty());
}

int main() {
    test_basic_ops();
    test_multithreaded_conservation();
    std::printf("test_treiber_stack PASSED\n");
    return 0;
}
