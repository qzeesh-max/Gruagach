#pragma once

#include "gruagach/gruagach.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace multi_tu {

inline constexpr std::uint64_t kLiveCanary = 0x4D554C5449545531ULL;
inline constexpr std::uint64_t kDeadCanary = 0xDEAD4D554C5449ULL;

struct TuNode : gruagach::Collectable {
    std::uint64_t canary = kLiveCanary;
    int id = 0;
    int origin_tu = 0;
    GC_PTR(TuNode) next = nullptr;
    GC_MANAGED TuNode* raw_peer = nullptr;
    std::unordered_map<int, GC_PTR(TuNode)> map_edges;

    TuNode(int i, int tu) : id(i), origin_tu(tu) {}
    ~TuNode();
};

// Base type for a TU-private managed subclass defined only inside tu_producer.cpp.
struct OpaqueTuBase {
    std::uint64_t canary = kLiveCanary;
    int kind = 0;
    virtual ~OpaqueTuBase() = default;
    virtual int secret_value() const noexcept = 0;
};

// Shared counters (defined in tu_producer.cpp).
extern std::atomic<std::size_t> g_tu_destroyed;
extern std::atomic<std::size_t> g_secret_destroyed;
extern std::vector<int> g_tu_dtor_order;
extern TuNode* g_tu_producer_global;

// Cross-TU identity probes.
gruagach::Collector* producer_collector_addr() noexcept;
gruagach::Collector* mutator_collector_addr() noexcept;
const void* producer_card_table_addr() noexcept;
const void* mutator_card_table_addr() noexcept;
const gruagach::TypeDescriptor* producer_node_desc() noexcept;
const gruagach::TypeDescriptor* mutator_node_desc() noexcept;

// tu_producer.cpp
TuNode* producer_make_node(int id);
TuNode* producer_clone_node(const TuNode& src);
void producer_create_cycle(int base_id);
void producer_create_ordered_chain(int id_a, int id_b, int id_c);
void producer_set_global(TuNode* n);
void* producer_make_secret_node(int value);
int producer_read_secret_value(const void* ptr);
void producer_allocate_burst(int count, int base_id);

// tu_mutator.cpp
void mutator_link_old_to_young(TuNode* old_node, int young_id);
void mutator_link_via_map(TuNode* old_node, int key, int young_id);
void mutator_allocate_garbage(int count, int base_id);
void mutator_run_worker_burst(int tid, int iters, std::atomic<std::size_t>& corruptions);

}  // namespace multi_tu
