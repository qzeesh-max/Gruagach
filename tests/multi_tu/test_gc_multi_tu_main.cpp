#include "shared_types.hpp"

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

#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
#if defined(__aarch64__)
    asm volatile(
        "mov x1, xzr\nmov x2, xzr\nmov x3, xzr\nmov x4, xzr\n"
        "mov x5, xzr\nmov x6, xzr\nmov x7, xzr\nmov x8, xzr\n"
        "mov x9, xzr\nmov x10, xzr\nmov x11, xzr\nmov x12, xzr\n"
        "mov x13, xzr\nmov x14, xzr\nmov x15, xzr\nmov x16, xzr\n"
        "mov x17, xzr\n"
        : : : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
              "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
#elif defined(__x86_64__)
    asm volatile(
        "xor %%rax, %%rax\nxor %%rcx, %%rcx\nxor %%rdx, %%rdx\n"
        "xor %%rsi, %%rsi\nxor %%rdi, %%rdi\nxor %%r8, %%r8\n"
        "xor %%r9, %%r9\nxor %%r10, %%r10\nxor %%r11, %%r11\n"
        : : : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
#endif
}

[[gnu::noinline]] void seed_tu_global() {
    multi_tu::TuNode* g = multi_tu::producer_make_node(777);
    g->next = multi_tu::producer_make_node(778);
    multi_tu::producer_set_global(g);
}

}  // namespace

int main(int argc, char** argv) {
    bool drain_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--drain-only") == 0) {
            drain_only = true;
        }
    }

    auto& gc = gruagach::Collector::instance();

    // 1. ODR & singleton identity across all 3 translation units.
    CHECK(multi_tu::producer_collector_addr() == &gc);
    CHECK(multi_tu::mutator_collector_addr() == &gc);
    CHECK(multi_tu::producer_card_table_addr() == &gruagach::detail::g_card_table[0]);
    CHECK(multi_tu::mutator_card_table_addr() == &gruagach::detail::g_card_table[0]);
    CHECK(multi_tu::producer_node_desc()->size == sizeof(multi_tu::TuNode));
    CHECK(multi_tu::mutator_node_desc()->size == sizeof(multi_tu::TuNode));
    CHECK(multi_tu::producer_node_desc()->ptr_offset_count ==
          multi_tu::mutator_node_desc()->ptr_offset_count);
    std::printf("[PASS] multi_tu_odr_identity\n");

    // 2. Cross-TU global root, Old->Young card-table write barrier, and STL map edges.
    seed_tu_global();
    gruagach::GcRoot<multi_tu::TuNode> old_root(multi_tu::producer_make_node(10));
    gruagach::GcRoot<multi_tu::TuNode> old_map_root(multi_tu::producer_make_node(20));
    gruagach::GcRoot<void> secret_root(multi_tu::producer_make_secret_node(314));
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }

    multi_tu::mutator_link_old_to_young(old_root.get(), 11);
    multi_tu::mutator_link_via_map(old_map_root.get(), 5, 21);
    multi_tu::mutator_allocate_garbage(64, 5000);
    multi_tu::producer_allocate_burst(32, 6000);

    if (!drain_only) {
        for (int r = 0; r < 3; ++r) {
            scrub_stack();
            const auto mst = gc.collect_minor();
            CHECK(mst.is_minor_gc);
            CHECK(old_root->next != nullptr && old_root->next->id == 11 &&
                  old_root->next->canary == multi_tu::kLiveCanary);
            CHECK(old_map_root->map_edges.at(5)->id == 21 &&
                  old_map_root->map_edges.at(5)->canary == multi_tu::kLiveCanary);
            CHECK(multi_tu::g_tu_producer_global != nullptr &&
                  multi_tu::g_tu_producer_global->id == 777 &&
                  multi_tu::g_tu_producer_global->next->id == 778);
            CHECK(multi_tu::producer_read_secret_value(secret_root.get()) == 314);
        }

        // Async minor GC variant.
        CHECK(gc.collect_minor_async());
        gc.wait_for_collection();
        gc.process_deletes();
    }
    CHECK(multi_tu::producer_read_secret_value(secret_root.get()) == 314);
    std::printf("[PASS] multi_tu_cross_tu_minor_major_and_secret\n");

    // 3. Clear roots and verify TU-private secret + global root reclaim cleanly.
    multi_tu::g_secret_destroyed.store(0);
    multi_tu::producer_set_global(nullptr);
    old_root = nullptr;
    old_map_root = nullptr;
    secret_root = nullptr;
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }
    gc.drain_all();
    CHECK(multi_tu::g_secret_destroyed.load() == 1);
    CHECK(gc.live_object_count() == 0);

    // 4. Cross-TU cycle reclamation and topological destruction ordering.
    multi_tu::g_tu_destroyed.store(0);
    multi_tu::producer_create_cycle(900);
    if (!drain_only) {
        scrub_stack();
        const auto st = gc.collect();
        CHECK(st.collected_objects >= 3);
    } else {
        gc.drain_all();
    }
    CHECK(multi_tu::g_tu_destroyed.load() == 3);

    multi_tu::g_tu_dtor_order.clear();
    multi_tu::producer_create_ordered_chain(1, 2, 3);
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    } else {
        gc.drain_all();
    }
    CHECK(multi_tu::g_tu_dtor_order.size() == 3);
    CHECK(multi_tu::g_tu_dtor_order[0] == 1 &&
          multi_tu::g_tu_dtor_order[1] == 2 &&
          multi_tu::g_tu_dtor_order[2] == 3);
    std::printf("[PASS] multi_tu_cycles_and_ordering\n");

    // 5. Multithreaded cross-TU allocation / clone churn.
    if (!drain_only) {
        std::atomic<std::size_t> corruptions{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([t, &corruptions]() {
                multi_tu::mutator_run_worker_burst(t, 200, corruptions);
            });
        }
        for (int c = 0; c < 6; ++c) {
            if (gc.collect_async()) {
                gc.wait_for_collection();
                gc.process_deletes();
            }
        }
        for (auto& w : workers) {
            w.join();
        }
        CHECK(corruptions.load() == 0);
        gc.drain_all();
        CHECK(gc.live_object_count() == 0);
        std::printf("[PASS] multi_tu_multithreaded_churn\n");
    }

    std::printf("test_gc_multi_tu%s: ALL PASSED\n", drain_only ? " (--drain-only)" : "");
    return 0;
}
