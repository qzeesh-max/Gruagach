#include "graph_types.hpp"

#include <cstdio>

int main() {
    auto& gc = gruagach::Collector::instance();
    std::printf("Gruagach Multi-TU Example (pid=%lld)\n",
                static_cast<long long>(gruagach::current_process_id()));

    {
        gruagach::GcRoot<example_mtu::GraphNode> root(example_mtu::build_sample_graph());
        example_mtu::spawn_unreachable_cycle();

        // First async Major GC promotes root graph and reclaims the cycle built in builder.cpp.
        if (gc.collect_async()) {
            gc.wait_for_collection();
            const std::size_t deleted = gc.process_deletes();
            std::printf("Async Major GC deleted %zu objects (live=%zu)\n",
                        deleted, gc.live_object_count());
        }

        // Attach a Young node from this TU to the Old root created in builder.cpp.
        root->links.emplace("young-peer", GC_PTR(example_mtu::GraphNode)(
                                              GC_NEW(example_mtu::GraphNode, "young-from-main")));
        const auto mst = gc.collect_minor();
        std::printf("Minor GC finished (minor=%d, live=%zu)\n",
                    mst.is_minor_gc ? 1 : 0, gc.live_object_count());
    }

    // Exiting scope drops GcRoot; drain remaining managed nodes cleanly.
    const std::size_t drained = gc.drain_all();
    std::printf("Drained %zu remaining objects (live=%zu)\n", drained, gc.live_object_count());
    return 0;
}
