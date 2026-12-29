#include "gruagach/gruagach.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct Node {
    std::string label;
    GC_MANAGED Node* next = nullptr;
    GC_PTR(Node) peer;
    GC_MANAGED std::vector<Node*> children;
    int* non_gc_ptr = nullptr;  // Ignored by reflection tracer.

    explicit Node(std::string lbl) : label(std::move(lbl)) {}
    ~Node() {
        std::printf("  [~Node] destroying '%s' on pid=%lld\n",
                    label.c_str(), static_cast<long long>(gruagach::current_process_id()));
    }
};

[[gnu::noinline]] static void scrub_stack() {
    volatile std::uintptr_t buf[256]{};
    asm volatile("" : : "r"(buf) : "memory");
}

[[gnu::noinline]] static void create_unreachable_cycle() {
    auto* a = GC_NEW(Node, "cycle-A");
    auto* b = GC_NEW(Node, "cycle-B");
    a->next = b;
    b->peer = a;
}

[[gnu::noinline]] static void run_live_root_phase(gruagach::Collector& gc) {
    // Keep a rooted object graph alive across the async collection.
    Node* volatile root = GC_NEW(Node, "root");
    root->children.push_back(GC_NEW(Node, "live-child"));

    // Allocate a cyclic pair that becomes unreachable immediately.
    create_unreachable_cycle();
    scrub_stack();

    // Run an async forked collection and dispatch deletes on main process.
    std::printf("\nStarting async forked collection...\n");
    if (gc.collect_async()) {
        gc.wait_for_collection();
        const auto st = gc.last_stats();
        std::printf("Fork child pid=%lld finished: stw_pause=%llu us, total=%llu us, queued_deletes=%zu\n",
                    static_cast<long long>(st.child_pid),
                    static_cast<unsigned long long>(st.stw_pause_us),
                    static_cast<unsigned long long>(st.total_time_us),
                    gc.pending_delete_count());

        std::printf("Dispatching deletes on main process:\n");
        const std::size_t deleted = gc.process_deletes();
        std::printf("Deleted %zu objects; live remaining=%zu\n", deleted, gc.live_object_count());
    }
    (void)root;
}

int main(int argc, char** argv) {
    std::printf("Gruagach C++26 Reflection GC Demo (main pid=%lld)\n",
                static_cast<long long>(gruagach::current_process_id()));

    auto& gc = gruagach::Collector::instance();
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--gc-log") == 0) {
            gc.set_log_level(gruagach::GcLogLevel::Info);
        } else if (std::strncmp(argv[i], "--gc-log=", 9) == 0) {
            gc.set_log_level(gruagach::parse_gc_log_level_env(argv[i] + 9));
        }
    }

    // 1. Inspect the compile-time reflected layout descriptor of Node.
    const auto& desc = gruagach::descriptor_of<Node>();
    std::printf("Reflected layout for '%s': size=%zu align=%zu ptr_offsets=%zu dyn_fields=%zu\n",
                desc.name, desc.size, desc.alignment,
                desc.ptr_offset_count, desc.dyn_field_count);
    for (std::size_t i = 0; i < desc.ptr_offset_count; ++i) {
        std::printf("  ptr_offset[%zu] = +%zu bytes\n", i, desc.ptr_offsets[i]);
    }

    // 2. Live-root + unreachable-cycle phase in its own frame so temporaries pop on return.
    run_live_root_phase(gc);

    // 3. After run_live_root_phase returns, root/live-child are unreachable.
    std::printf("\nDropping root and running final synchronous collect:\n");
    scrub_stack();
    const auto final_st = gc.collect();
    std::printf("Collected %zu objects (reclaimed %zu bytes, stw=%llu us, live=%zu)\n",
                final_st.collected_objects,
                final_st.bytes_reclaimed,
                static_cast<unsigned long long>(final_st.stw_pause_us),
                final_st.live_objects);
    return 0;
}
