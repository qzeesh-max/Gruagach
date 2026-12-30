#include "plugin_api.hpp"

#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

struct LibHandle {
#if defined(_WIN32)
    HMODULE mod = nullptr;
    bool open(const char* p) noexcept { mod = LoadLibraryA(p); return mod != nullptr; }
    void* sym(const char* n) noexcept { return reinterpret_cast<void*>(GetProcAddress(mod, n)); }
    void close() noexcept { if (mod) { FreeLibrary(mod); mod = nullptr; } }
#else
    void* mod = nullptr;
    bool open(const char* p) noexcept { mod = dlopen(p, RTLD_NOW | RTLD_LOCAL); return mod != nullptr; }
    void* sym(const char* n) noexcept { return dlsym(mod, n); }
    void close() noexcept { if (mod) { dlclose(mod); mod = nullptr; } }
#endif
};

}  // namespace

int main() {
    auto& gc = gruagach::Collector::instance();
    std::printf("Gruagach Shared-Plugin Example (pid=%lld)\n",
                static_cast<long long>(gruagach::current_process_id()));

    LibHandle plugin;
    if (!plugin.open(GRUAGACH_SAMPLE_PLUGIN_PATH)) {
        std::fprintf(stderr, "Failed to load sample plugin: %s\n", GRUAGACH_SAMPLE_PLUGIN_PATH);
        return 1;
    }

    auto reg = reinterpret_cast<sample_plugin::RegisterFn>(plugin.sym("plugin_register"));
    auto unreg = reinterpret_cast<sample_plugin::UnregisterFn>(plugin.sym("plugin_unregister"));
    auto make_graph = reinterpret_cast<sample_plugin::MakeGraphFn>(plugin.sym("plugin_make_graph"));
    auto spawn_cycle = reinterpret_cast<sample_plugin::MakeGarbageFn>(plugin.sym("plugin_spawn_cycle"));
    auto cached_id = reinterpret_cast<sample_plugin::GetCachedIdFn>(plugin.sym("plugin_cached_id"));
    if (!reg || !unreg || !make_graph || !spawn_cycle || !cached_id) {
        std::fprintf(stderr, "Missing plugin symbols\n");
        plugin.close();
        return 1;
    }

    reg();
    {
        gruagach::GcRoot<sample_plugin::PluginPacket> pkt(make_graph(10));
        spawn_cycle(20);
        const auto st = gc.collect();
        std::printf("Collected %zu objects (plugin global + packet live=%zu, pkt=%d->%d, cached=%d)\n",
                    st.collected_objects, st.live_objects, pkt->id, pkt->next->id, cached_id());
        (void)gc.collect_minor();
        std::printf("After Minor GC: cached=%d\n", cached_id());
    }

    // Clear plugin roots and collect ALL plugin-owned objects before unloading the DSO.
    unreg();
    const std::size_t drained = gc.drain_all();
    std::printf("Before unload drained %zu objects (live=%zu)\n", drained, gc.live_object_count());
    plugin.close();

    std::printf("Plugin unloaded cleanly.\n");
    return 0;
}
