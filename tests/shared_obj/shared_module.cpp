#include "shared_api.hpp"

#include <atomic>

namespace shared_test {

namespace {

SharedNode* g_dso_global = nullptr;
std::atomic<std::size_t> g_secret_destroyed{0};

struct ModuleSecretNode {
    std::uint64_t canary = kLiveCanary;
    int value = 0;
    GC_PTR(SharedNode) child = nullptr;

    explicit ModuleSecretNode(int v) noexcept : value(v) {
        child = GC_NEW(SharedNode, v + 500, 1);
    }
    ~ModuleSecretNode() noexcept {
        canary = kDeadCanary;
        g_secret_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

}  // namespace

gruagach::Collector* dso_collector_addr() noexcept {
    return &gruagach::Collector::instance();
}

const void* dso_card_table_addr() noexcept {
    return &gruagach::detail::g_card_table[0];
}

SharedNode* dso_make_node(int id) noexcept {
    return GC_NEW(SharedNode, id, 1);
}

void dso_link_old_to_young(SharedNode* old_host_node, int young_id) noexcept {
    if (old_host_node == nullptr) {
        return;
    }
    SharedNode* young = GC_NEW(SharedNode, young_id, 1);
    old_host_node->next = young;
}

void dso_set_global_root(int id) noexcept {
    SharedNode* n = GC_NEW(SharedNode, id, 1);
    n->next = GC_NEW(SharedNode, id + 1, 1);
    g_dso_global = n;
}

void dso_clear_global_root() noexcept {
    g_dso_global = nullptr;
}

int dso_get_global_root_id() noexcept {
    if (g_dso_global == nullptr || g_dso_global->canary != kLiveCanary) {
        return -1;
    }
    if (g_dso_global->next == nullptr || g_dso_global->next->canary != kLiveCanary) {
        return -2;
    }
    return g_dso_global->id;
}

void dso_allocate_garbage(int count, int base_id) noexcept {
    for (int i = 0; i < count; ++i) {
        auto* a = GC_NEW(SharedNode, base_id + i, 1);
        auto* b = GC_NEW(SharedNode, base_id + i + 10000, 1);
        a->next = b;
        b->raw_peer = a;
    }
}

void* dso_make_secret_node(int val) noexcept {
    return GC_NEW(ModuleSecretNode, val);
}

int dso_read_secret_value(const void* p) noexcept {
    const auto* s = static_cast<const ModuleSecretNode*>(p);
    if (s == nullptr || s->canary != kLiveCanary || s->child == nullptr ||
        s->child->canary != kLiveCanary) {
        return -1;
    }
    return s->value;
}

std::size_t dso_secret_destroyed_count() noexcept {
    return g_secret_destroyed.load(std::memory_order_acquire);
}

void dso_reset_secret_destroyed_count() noexcept {
    g_secret_destroyed.store(0, std::memory_order_release);
}

}  // namespace shared_test
