#pragma once

#include "gruagach/gruagach.hpp"

#include <string>
#include <unordered_map>

namespace example_mtu {

struct GraphNode : gruagach::Collectable {
    std::string name;
    GC_PTR(GraphNode) next = nullptr;
    std::unordered_map<std::string, GC_PTR(GraphNode)> links;

    explicit GraphNode(std::string n);
    ~GraphNode();
};

GraphNode* build_sample_graph();
void spawn_unreachable_cycle();

}  // namespace example_mtu
