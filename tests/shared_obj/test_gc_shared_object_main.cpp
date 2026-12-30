#include "shared_api.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
#if defined(__aarch64__)
    asm volatile(
        "mov x1, xzr\nmov x2, xzr\nmov x3, xzr\nmov x4, xzr\n"
        "mov x5, xzr\nmov x6, xzr\nmov x7, xzr\nmov x8, xzr\n"
        "mov x9, xzr\nmov x10, xzr\nmov x11, xzr\nmov x12, xzr\n"
        "mov x13, xzr\nmov x14, xzr\nmov x15, xzr\nmov x16, xzr\n"
        "mov x17, xzr\n"
        : : : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
              "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
#elif defined(__x86_64__)
    asm volatile(
        "xor %%rax, %%rax\nxor %%rcx, %%rcx\nxor %%rdx, %%rdx\n"
        "xor %%rsi, %%rsi\nxor %%rdi, %%rdi\nxor %%r8, %%r8\n"
        "xor %%r9, %%r9\nxor %%r10, %%r10\nxor %%r11, %%r11\n"
        : : : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
#endif
}

struct DynLib {
#if defined(_WIN32)
    HMODULE handle = nullptr;
    bool open(const char* path) noexcept {
        handle = LoadLibraryA(path);
        return handle != nullptr;
    }
    void* sym(const char* name) noexcept {
        return reinterpret_cast<void*>(GetProcAddress(handle, name));
    }
    void close() noexcept {
        if (handle != nullptr) {
            FreeLibrary(handle);
            handle = nullptr;
        }
    }
#else
    void* handle = nullptr;
    bool open(const char* path) noexcept {
        handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        return handle != nullptr;
    }
    void* sym(const char* name) noexcept {
        return dlsym(handle, name);
    }
    void close() noexcept {
        if (handle != nullptr) {
            dlclose(handle);
            handle = nullptr;
        }
    }
#endif
};

template <typename Fn>
Fn load_fn(DynLib& lib, const char* name) {
    void* p = lib.sym(name);
    CHECK(p != nullptr);
    return reinterpret_cast<Fn>(p);
}

[[gnu::noinline]] void seed_dso_global() {
    shared_test::dso_set_global_root(500);
}

}  // namespace

int main(int argc, char** argv) {
    bool drain_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--drain-only") == 0) {
            drain_only = true;
        }
    }

    auto& gc = gruagach::Collector::instance();

    // 1. Verify singleton & card-table identity across host and linked DSO.
    CHECK(shared_test::dso_collector_addr() == &gc);
    CHECK(shared_test::dso_card_table_addr() == &gruagach::detail::g_card_table[0]);
    std::printf("[PASS] shared_obj_singleton_and_card_table_identity\n");

    // 2. Linked DSO global root + cross-DSO Old->Young card barrier + DSO-private type.
    seed_dso_global();
    gruagach::GcRoot<shared_test::SharedNode> host_old(GC_NEW(shared_test::SharedNode, 10, 0));
    gruagach::GcRoot<void> dso_secret(shared_test::dso_make_secret_node(888));
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }

    shared_test::dso_link_old_to_young(host_old.get(), 11);
    shared_test::dso_allocate_garbage(48, 2000);

    if (!drain_only) {
        for (int r = 0; r < 3; ++r) {
            scrub_stack();
            const auto mst = gc.collect_minor();
            CHECK(mst.is_minor_gc);
            CHECK(host_old->next != nullptr && host_old->next->id == 11 &&
                  host_old->next->canary == shared_test::kLiveCanary);
            CHECK(shared_test::dso_get_global_root_id() == 500);
            CHECK(shared_test::dso_read_secret_value(dso_secret.get()) == 888);
        }
    }

    shared_test::dso_reset_secret_destroyed_count();
    shared_test::dso_clear_global_root();
    host_old = nullptr;
    dso_secret = nullptr;
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }
    gc.drain_all();
    CHECK(shared_test::dso_secret_destroyed_count() == 1);
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] shared_obj_linked_dso_globals_barrier_and_secret\n");

    // 3. Dynamic dlopen() / LoadLibraryA() plugin lifecycle.
    DynLib plugin;
    if (!plugin.open(GRUAGACH_TEST_PLUGIN_PATH)) {
        std::fprintf(stderr, "Failed to load plugin: %s\n", GRUAGACH_TEST_PLUGIN_PATH);
        return 1;
    }

    using CollectorFn = gruagach::Collector* (*)() noexcept;
    using CardTableFn = const void* (*)() noexcept;
    using VoidFn = void (*)() noexcept;
    using IntArgFn = void (*)(int) noexcept;
    using IntRetFn = int (*)() noexcept;
    using LinkFn = void (*)(shared_test::SharedNode*, int) noexcept;
    using CountFn = std::size_t (*)() noexcept;

    auto p_collector = load_fn<CollectorFn>(plugin, "gc_plugin_collector_addr");
    auto p_card = load_fn<CardTableFn>(plugin, "gc_plugin_card_table_addr");
    auto p_reg = load_fn<VoidFn>(plugin, "gc_plugin_register_globals");
    auto p_unreg = load_fn<VoidFn>(plugin, "gc_plugin_unregister_globals");
    auto p_set_g = load_fn<IntArgFn>(plugin, "gc_plugin_set_global_root");
    auto p_get_g = load_fn<IntRetFn>(plugin, "gc_plugin_get_global_root_value");
    auto p_clr_g = load_fn<VoidFn>(plugin, "gc_plugin_clear_global_root");
    auto p_cycle = load_fn<IntArgFn>(plugin, "gc_plugin_create_cycle");
    auto p_link = load_fn<LinkFn>(plugin, "gc_plugin_link_host_node");
    auto p_dtors = load_fn<CountFn>(plugin, "gc_plugin_destroyed_count");
    auto p_reset = load_fn<VoidFn>(plugin, "gc_plugin_reset_destroyed_count");

    CHECK(p_collector() == &gc);
    CHECK(p_card() == &gruagach::detail::g_card_table[0]);

    p_reg();
    p_reset();
    p_set_g(700);
    gruagach::GcRoot<shared_test::SharedNode> plugin_host_old(
        GC_NEW(shared_test::SharedNode, 30, 0));
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }

    p_link(plugin_host_old.get(), 31);
    p_cycle(900);

    if (!drain_only) {
        scrub_stack();
        (void)gc.collect_minor();
        CHECK(plugin_host_old->next != nullptr && plugin_host_old->next->id == 31 &&
              plugin_host_old->next->canary == shared_test::kLiveCanary);
        CHECK(p_get_g() == 700);

        scrub_stack();
        (void)gc.collect();
        CHECK(p_get_g() == 700);
        // Unreachable plugin cycle (2 objects) should be destroyed while global cycle stays alive.
        CHECK(p_dtors() == 2);
    }

    // Clear plugin roots and collect BEFORE unregistering and unloading the plugin.
    p_clr_g();
    plugin_host_old = nullptr;
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }
    gc.drain_all();
    CHECK(p_dtors() == 4);
    CHECK(gc.live_object_count() == 0);

    p_unreg();
    plugin.close();

    // Post-unload GC sanity check.
    if (!drain_only) {
        scrub_stack();
        (void)gc.collect();
    }
    gc.drain_all();
    CHECK(gc.live_object_count() == 0);
    std::printf("[PASS] shared_obj_dlopen_plugin_lifecycle\n");

    std::printf("test_gc_shared_object%s: ALL PASSED\n", drain_only ? " (--drain-only)" : "");
    return 0;
}
