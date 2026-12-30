#include "shared_types.hpp"

namespace multi_tu {

std::atomic<std::size_t> g_tu_destroyed{0};
std::atomic<std::size_t> g_secret_destroyed{0};
std::vector<int> g_tu_dtor_order;
TuNode* g_tu_producer_global = nullptr;

TuNode::~TuNode() {
    canary = kDeadCanary;
    g_tu_destroyed.fetch_add(1, std::memory_order_relaxed);
    if (origin_tu == 99) {
        g_tu_dtor_order.push_back(id);
    }
}

namespace {

// Managed subclass whose definition and TypeDescriptor exist ONLY in this TU.
struct TuPrivateSecret final : OpaqueTuBase {
    int secret = 0;
    GC_PTR(TuNode) child = nullptr;

    explicit TuPrivateSecret(int s) : secret(s) {
        kind = 42;
        child = GC_NEW(TuNode, s + 1000, 1);
    }
    ~TuPrivateSecret() override {
        canary = kDeadCanary;
        g_secret_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
    int secret_value() const noexcept override { return secret; }
};

}  // namespace

gruagach::Collector* producer_collector_addr() noexcept {
    return &gruagach::Collector::instance();
}

const void* producer_card_table_addr() noexcept {
    return &gruagach::detail::g_card_table[0];
}

const gruagach::TypeDescriptor* producer_node_desc() noexcept {
    return &gruagach::descriptor_of<TuNode>();
}

TuNode* producer_make_node(int id) {
    return GC_NEW(TuNode, id, 1);
}

TuNode* producer_clone_node(const TuNode& src) {
    return src.gc_clone();
}

[[gnu::noinline]] void producer_create_cycle(int base_id) {
    auto* a = GC_NEW(TuNode, base_id, 1);
    auto* b = GC_NEW(TuNode, base_id + 1, 1);
    auto* c = GC_NEW(TuNode, base_id + 2, 1);
    a->next = b;
    b->map_edges.emplace(1, GC_PTR(TuNode)(c));
    c->raw_peer = a;
}

[[gnu::noinline]] void producer_create_ordered_chain(int id_a, int id_b, int id_c) {
    auto* a = GC_NEW(TuNode, id_a, 99);
    auto* b = GC_NEW(TuNode, id_b, 99);
    auto* c = GC_NEW(TuNode, id_c, 99);
    a->next = b;
    b->map_edges.emplace(7, GC_PTR(TuNode)(c));
}

void producer_set_global(TuNode* n) {
    g_tu_producer_global = n;
}

void* producer_make_secret_node(int value) {
    return static_cast<OpaqueTuBase*>(GC_NEW(TuPrivateSecret, value));
}

int producer_read_secret_value(const void* ptr) {
    const auto* base = static_cast<const OpaqueTuBase*>(ptr);
    return (base != nullptr && base->canary == kLiveCanary) ? base->secret_value() : -1;
}

void producer_allocate_burst(int count, int base_id) {
    for (int i = 0; i < count; ++i) {
        volatile auto* n = GC_NEW(TuNode, base_id + i, 1);
        (void)n;
    }
}

}  // namespace multi_tu
