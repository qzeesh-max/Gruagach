#include "shared_types.hpp"

namespace multi_tu {

gruagach::Collector* mutator_collector_addr() noexcept {
    return &gruagach::Collector::instance();
}

const void* mutator_card_table_addr() noexcept {
    return &gruagach::detail::g_card_table[0];
}

const gruagach::TypeDescriptor* mutator_node_desc() noexcept {
    return &gruagach::descriptor_of<TuNode>();
}

void mutator_link_old_to_young(TuNode* old_node, int young_id) {
    auto* young = GC_NEW(TuNode, young_id, 2);
    old_node->next = young;
}

void mutator_link_via_map(TuNode* old_node, int key, int young_id) {
    auto* young = GC_NEW(TuNode, young_id, 2);
    old_node->map_edges.emplace(key, GC_PTR(TuNode)(young));
}

void mutator_allocate_garbage(int count, int base_id) {
    for (int i = 0; i < count; ++i) {
        auto* n = GC_NEW(TuNode, base_id + i, 2);
        n->raw_peer = n;
    }
}

void mutator_run_worker_burst(int tid, int iters, std::atomic<std::size_t>& corruptions) {
    gruagach::GcRoot<TuNode> root(producer_make_node(tid * 10000));
    for (int i = 0; i < iters; ++i) {
        auto* child = GC_NEW(TuNode, tid * 10000 + i + 1, 2);
        root->next = child;
        if (root->canary != kLiveCanary || child->canary != kLiveCanary) {
            corruptions.fetch_add(1, std::memory_order_relaxed);
        }
        if ((i & 7) == 0) {
            auto* cloned = producer_clone_node(*child);
            if (cloned->canary != kLiveCanary) {
                corruptions.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}

}  // namespace multi_tu
