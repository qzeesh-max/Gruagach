#include "plugin_api.hpp"

#include <cstdio>

#if defined(_WIN32)
#define SAMPLE_PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define SAMPLE_PLUGIN_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

struct PluginItem {
    int id = 0;
    GC_PTR(PluginItem) peer = nullptr;

    explicit PluginItem(int i) noexcept : id(i) {}
    ~PluginItem() noexcept {
        std::printf("  [~PluginItem] id=%d destroyed on pid=%lld\n",
                    id, static_cast<long long>(gruagach::current_process_id()));
    }
};

PluginItem* g_cached_item = nullptr;

}  // namespace

SAMPLE_PLUGIN_EXPORT void plugin_register() noexcept {
    (void)gruagach::Collector::instance().register_module_globals(
        reinterpret_cast<const void*>(&plugin_register));
}

SAMPLE_PLUGIN_EXPORT void plugin_unregister() noexcept {
    g_cached_item = nullptr;
    gruagach::Collector::instance().unregister_module_globals(
        reinterpret_cast<const void*>(&plugin_register));
}

SAMPLE_PLUGIN_EXPORT sample_plugin::PluginPacket* plugin_make_graph(int base_id) noexcept {
    auto* a = GC_NEW(sample_plugin::PluginPacket, base_id, nullptr);
    auto* b = GC_NEW(sample_plugin::PluginPacket, base_id + 1, nullptr);
    a->next = b;
    g_cached_item = GC_NEW(PluginItem, base_id + 100);
    return a;
}

SAMPLE_PLUGIN_EXPORT void plugin_spawn_cycle(int base_id) noexcept {
    auto* x = GC_NEW(PluginItem, base_id);
    auto* y = GC_NEW(PluginItem, base_id + 1);
    x->peer = y;
    y->peer = x;
}

SAMPLE_PLUGIN_EXPORT int plugin_cached_id() noexcept {
    return g_cached_item != nullptr ? g_cached_item->id : -1;
}
