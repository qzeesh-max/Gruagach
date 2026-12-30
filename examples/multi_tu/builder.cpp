#include "graph_types.hpp"

#include <cstdio>

namespace example_mtu {

GraphNode::GraphNode(std::string n) : name(std::move(n)) {}

GraphNode::~GraphNode() {
    std::printf("  [~GraphNode] destroying '%s' on pid=%lld\n",
                name.c_str(),
                static_cast<long long>(gruagach::current_process_id()));
}

GraphNode* build_sample_graph() {
    auto* root = GC_NEW(GraphNode, "root");
    auto* child = GC_NEW(GraphNode, "child");
    root->next = child;
    root->links.emplace("cloned", child->gc_clone());
    return root;
}

[[gnu::noinline]] void spawn_unreachable_cycle() {
    auto* a = GC_NEW(GraphNode, "cycle-A");
    auto* b = GC_NEW(GraphNode, "cycle-B");
    a->next = b;
    b->links.emplace("back", GC_PTR(GraphNode)(a));
}

}  // namespace example_mtu
