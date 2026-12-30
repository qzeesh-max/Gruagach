#include "shared_api.hpp"

#include <atomic>

#if defined(_WIN32)
#define GC_PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define GC_PLUGIN_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

std::atomic<std::size_t> g_plugin_destroyed{0};

struct PluginSecretNode {
    std::uint64_t canary = shared_test::kLiveCanary;
    int value = 0;
    GC_PTR(PluginSecretNode) peer = nullptr;

    explicit PluginSecretNode(int v) noexcept : value(v) {}
    ~PluginSecretNode() noexcept {
        canary = shared_test::kDeadCanary;
        g_plugin_destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

PluginSecretNode* g_plugin_global = nullptr;

}  // namespace

GC_PLUGIN_EXPORT gruagach::Collector* gc_plugin_collector_addr() noexcept {
    return &gruagach::Collector::instance();
}

GC_PLUGIN_EXPORT const void* gc_plugin_card_table_addr() noexcept {
    return &gruagach::detail::g_card_table[0];
}

GC_PLUGIN_EXPORT void gc_plugin_register_globals() noexcept {
    (void)gruagach::Collector::instance().register_module_globals(
        reinterpret_cast<const void*>(&gc_plugin_register_globals));
}

GC_PLUGIN_EXPORT void gc_plugin_unregister_globals() noexcept {
    gruagach::Collector::instance().unregister_module_globals(
        reinterpret_cast<const void*>(&gc_plugin_register_globals));
}

GC_PLUGIN_EXPORT void gc_plugin_set_global_root(int val) noexcept {
    auto* a = GC_NEW(PluginSecretNode, val);
    auto* b = GC_NEW(PluginSecretNode, val + 1);
    a->peer = b;
    b->peer = a;
    g_plugin_global = a;
}

GC_PLUGIN_EXPORT int gc_plugin_get_global_root_value() noexcept {
    if (g_plugin_global == nullptr || g_plugin_global->canary != shared_test::kLiveCanary) {
        return -1;
    }
    if (g_plugin_global->peer == nullptr ||
        g_plugin_global->peer->canary != shared_test::kLiveCanary) {
        return -2;
    }
    return g_plugin_global->value;
}

GC_PLUGIN_EXPORT void gc_plugin_clear_global_root() noexcept {
    g_plugin_global = nullptr;
}

GC_PLUGIN_EXPORT void gc_plugin_create_cycle(int val) noexcept {
    auto* a = GC_NEW(PluginSecretNode, val);
    auto* b = GC_NEW(PluginSecretNode, val + 1);
    a->peer = b;
    b->peer = a;
}

GC_PLUGIN_EXPORT void gc_plugin_link_host_node(shared_test::SharedNode* host_node,
                                               int young_id) noexcept {
    if (host_node == nullptr) {
        return;
    }
    auto* child = GC_NEW(shared_test::SharedNode, young_id, 2);
    host_node->next = child;
}

GC_PLUGIN_EXPORT std::size_t gc_plugin_destroyed_count() noexcept {
    return g_plugin_destroyed.load(std::memory_order_acquire);
}

GC_PLUGIN_EXPORT void gc_plugin_reset_destroyed_count() noexcept {
    g_plugin_destroyed.store(0, std::memory_order_release);
}
