#include "gruagach/gruagach.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__); \
            std::abort();                                                                   \
        }                                                                                   \
    } while (false)

namespace {

struct LogNode : gruagach::Collectable {
    int id = 0;
    GC_PTR(LogNode) next;
    explicit LogNode(int v) : id(v) {}
};

struct CaptureSink {
    mutable std::mutex mu;
    std::vector<std::string> lines;

    static void callback(const char* line, std::size_t len, void* user_data) noexcept {
        auto* self = static_cast<CaptureSink*>(user_data);
        try {
            std::lock_guard<std::mutex> lock(self->mu);
            self->lines.emplace_back(line, len);
        } catch (...) {
        }
    }

    std::string joined() const {
        std::lock_guard<std::mutex> lock(mu);
        std::string out;
        for (const auto& l : lines) {
            out += l;
        }
        return out;
    }

    bool contains(const char* needle) const {
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& l : lines) {
            if (l.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        lines.clear();
    }
};

#if defined(__SANITIZE_ADDRESS__)
[[gnu::noinline, gnu::no_sanitize_address]]
#else
[[gnu::noinline]]
#endif
void scrub_stack() {
    volatile std::uintptr_t buf[2048]{};
    asm volatile("" : : "r"(buf) : "memory");
}

[[gnu::noinline]] void alloc_garbage(int count) {
    for (int i = 0; i < count; ++i) {
        auto* n = GC_NEW(LogNode, i);
        (void)n;
    }
}

void test_env_parsing_and_byte_formatting() {
    using gruagach::GcLogLevel;
    CHECK(gruagach::parse_gc_log_level_env(nullptr) == GcLogLevel::Off);
    CHECK(gruagach::parse_gc_log_level_env("") == GcLogLevel::Off);
    CHECK(gruagach::parse_gc_log_level_env("off") == GcLogLevel::Off);
    CHECK(gruagach::parse_gc_log_level_env("0") == GcLogLevel::Off);
    CHECK(gruagach::parse_gc_log_level_env("bogus") == GcLogLevel::Off);

    CHECK(gruagach::parse_gc_log_level_env("1") == GcLogLevel::Info);
    CHECK(gruagach::parse_gc_log_level_env("info") == GcLogLevel::Info);
    CHECK(gruagach::parse_gc_log_level_env("INFO") == GcLogLevel::Info);
    CHECK(gruagach::parse_gc_log_level_env("gc") == GcLogLevel::Info);

    CHECK(gruagach::parse_gc_log_level_env("debug") == GcLogLevel::Debug);
    CHECK(gruagach::parse_gc_log_level_env("gc*") == GcLogLevel::Debug);

    CHECK(gruagach::parse_gc_log_level_env("trace") == GcLogLevel::Trace);
    CHECK(gruagach::parse_gc_log_level_env("GC+AGE=TRACE") == GcLogLevel::Trace);

    char buf[32];
    gruagach::format_gc_bytes(0, buf, sizeof(buf));
    CHECK(std::strcmp(buf, "0K") == 0);
    gruagach::format_gc_bytes(512, buf, sizeof(buf));
    CHECK(std::strcmp(buf, "512B") == 0);
    gruagach::format_gc_bytes(4096, buf, sizeof(buf));
    CHECK(std::strcmp(buf, "4K") == 0);
    gruagach::format_gc_bytes(2 * 1024 * 1024, buf, sizeof(buf));
    CHECK(std::strcmp(buf, "2M") == 0);
    gruagach::format_gc_bytes(3 * 1024 * 1024 + 512 * 1024, buf, sizeof(buf));
    CHECK(std::strcmp(buf, "3.5M") == 0);
    gruagach::format_gc_bytes(1024ULL * 1024ULL * 1024ULL, buf, sizeof(buf));
    CHECK(std::strcmp(buf, "1G") == 0);
}

void test_off_emits_nothing(gruagach::Collector& gc, CaptureSink& sink) {
    sink.clear();
    gruagach::CollectorConfig cfg = gc.config();
    cfg.log.level = gruagach::GcLogLevel::Off;
    cfg.log.sink = &CaptureSink::callback;
    cfg.log.sink_user_data = &sink;
    cfg.log.stream = nullptr;
    gc.configure(cfg);

    alloc_garbage(8);
    scrub_stack();
    (void)gc.collect();
    gc.flush_logs();
    CHECK(sink.lines.empty());
    (void)gc.drain_all();
    gc.flush_logs();
}

void test_info_sync_logging(gruagach::Collector& gc, CaptureSink& sink) {
    sink.clear();
    gruagach::CollectorConfig cfg = gc.config();
    cfg.log.level = gruagach::GcLogLevel::Info;
    cfg.log.show_uptime = true;
    cfg.log.show_tags = true;
    cfg.log.sink = &CaptureSink::callback;
    cfg.log.sink_user_data = &sink;
    gc.configure(cfg);

    alloc_garbage(16);
    scrub_stack();
    const auto before_cycle = gc.cycle_count();
    const auto st = gc.collect();
    gc.flush_logs();

    CHECK(gc.cycle_count() == before_cycle + 1);
    CHECK(st.cycle_id == before_cycle);
    CHECK(st.collected_objects >= 1 && st.collected_objects <= 16);
    CHECK(st.heap_before_bytes > 0);
    CHECK(st.eden.before_objects == 16);
    CHECK(st.threads_snapshotted >= 1);
    CHECK(st.adopted_objects == 16);

    CHECK(sink.contains("[info ]"));
    CHECK(sink.contains("Pause Snapshot (Sync Collect)"));
    CHECK(sink.contains("Concurrent Trace"));
    CHECK(sink.contains("Cycle Complete"));
    CHECK(sink.contains("ms"));
    CHECK(!sink.contains("[debug]"));
    CHECK(!sink.contains("[trace]"));
    (void)gc.drain_all();
    gc.flush_logs();
}

void test_debug_trace_generational_promotion(gruagach::Collector& gc, CaptureSink& sink) {
    sink.clear();
    gruagach::CollectorConfig cfg = gc.config();
    cfg.log.level = gruagach::GcLogLevel::Trace;
    cfg.log.show_uptime = true;
    cfg.log.show_tags = true;
    cfg.log.tenuring_threshold = 3;
    cfg.log.sink = &CaptureSink::callback;
    cfg.log.sink_user_data = &sink;
    gc.configure(cfg);

    gruagach::GcRoot<LogNode> survivor(GC_NEW(LogNode, 42));

    // Cycle age=0 (Eden -> Eden survivor, age bucket 0)
    scrub_stack();
    const auto s0 = gc.collect();
    CHECK(s0.eden.before_objects >= 1);
    CHECK(s0.eden.after_objects >= 1);
    CHECK(s0.age_objects[0] >= 1);
    CHECK(s0.promoted_objects == 0);

    // Cycle age=1 (Survivor -> Survivor)
    scrub_stack();
    const auto s1 = gc.collect();
    CHECK(s1.survivor.before_objects >= 1);
    CHECK(s1.survivor.after_objects >= 1);
    CHECK(s1.age_objects[1] >= 1);
    CHECK(s1.promoted_objects == 0);

    // Cycle age=2 (Survivor -> Survivor)
    scrub_stack();
    const auto s2 = gc.collect();
    CHECK(s2.survivor.before_objects >= 1);
    CHECK(s2.survivor.after_objects >= 1);
    CHECK(s2.age_objects[2] >= 1);
    CHECK(s2.promoted_objects == 0);

    // Cycle age=3 (Survivor -> PROMOTED to Old!)
    scrub_stack();
    const auto s3 = gc.collect();
    CHECK(s3.survivor.before_objects >= 1);
    CHECK(s3.old_gen.after_objects >= 1);
    CHECK(s3.promoted_objects >= 1);
    CHECK(s3.promoted_bytes > 0);
    CHECK(s3.age_objects[3] >= 1);

    // Cycle age=4 (Old -> Old)
    scrub_stack();
    const auto s4 = gc.collect();
    gc.flush_logs();
    CHECK(s4.old_gen.before_objects >= 1);
    CHECK(s4.old_gen.after_objects >= 1);
    CHECK(s4.age_objects[4] >= 1);
    CHECK(s4.promoted_objects == 0);

    CHECK(sink.contains("[gc,start  ]"));
    CHECK(sink.contains("[gc,phases ]"));
    CHECK(sink.contains("Suspend & Root Snapshot:"));
    CHECK(sink.contains("Intake Adopt & Fork:"));
    CHECK(sink.contains("Main-Process Delete Dispatch:"));
    CHECK(sink.contains("[gc,heap   ]"));
    CHECK(sink.contains("Eden:"));
    CHECK(sink.contains("Survivor:"));
    CHECK(sink.contains("Old:"));
    CHECK(sink.contains("promoted=1/"));
    CHECK(sink.contains("[trace][gc,age"));
    CHECK(sink.contains("Desired tenuring threshold: 3"));
    CHECK(sink.contains("- age  3:"));

    survivor = nullptr;
    (void)gc.drain_all();
    gc.flush_logs();
}

void test_async_and_drain_logging(gruagach::Collector& gc, CaptureSink& sink) {
    CHECK(gc.drain_all() == 0);
    sink.clear();
    gc.set_log_level(gruagach::GcLogLevel::Debug);

    alloc_garbage(12);
    scrub_stack();
    CHECK(gc.collect_async());
    gc.wait_for_collection();
    const std::size_t deleted = gc.process_deletes();
    gc.flush_logs();
    CHECK(deleted >= 1 && deleted <= 12);

    CHECK(sink.contains("Pause Snapshot (Async Collect)"));
    CHECK(sink.contains("Concurrent Trace"));
    CHECK(sink.contains("Delete Dispatch (deleted="));

    (void)gc.drain_all();
    gc.flush_logs();
    sink.clear();
    alloc_garbage(5);
    CHECK(gc.drain_all() == 5);
    gc.flush_logs();
    CHECK(sink.contains("Pause Full (Drain All)"));
    CHECK(sink.contains("->0K (drained=5)"));
}

struct BlockingSink {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    std::atomic<int> line_count{0};
    std::thread::id sink_tid{};
    std::atomic<bool> saw_drop_warn{false};

    static void callback(const char* line, std::size_t len, void* user_data) noexcept {
        auto* self = static_cast<BlockingSink*>(user_data);
        self->sink_tid = std::this_thread::get_id();
        const int idx = self->line_count.fetch_add(1, std::memory_order_relaxed);
        if (idx == 0) {
            self->entered.store(true, std::memory_order_release);
            while (!self->release.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (std::string_view(line, len).find("[warn ]") != std::string_view::npos) {
            self->saw_drop_warn.store(true, std::memory_order_release);
        }
    }
};

void test_non_blocking_slow_sink_and_overflow_drop() {
    using namespace std::chrono;

    BlockingSink bsink;
    gruagach::AsyncGcLogger logger;
    gruagach::GcLogConfig cfg{};
    cfg.level = gruagach::GcLogLevel::Info;
    cfg.sink = &BlockingSink::callback;
    cfg.sink_user_data = &bsink;
    logger.configure(cfg);

    gruagach::GcLogRecord rec{};
    rec.kind = gruagach::GcLogEventKind::Dispatch;
    rec.dispatch.cycle_id = 1;
    rec.dispatch.deleted_objects = 1;

    // 1. Enqueue first record and wait until the background worker is blocked inside sink.
    CHECK(logger.enqueue(rec));
    while (!bsink.entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    // 2. Flood past ring capacity: producers must NEVER block and must drop cleanly.
    const std::size_t flood = gruagach::AsyncGcLogger::kRingCapacity + 64;
    const auto t0 = steady_clock::now();
    std::size_t dropped_local = 0;
    for (std::size_t i = 0; i < flood; ++i) {
        rec.dispatch.cycle_id = static_cast<std::uint64_t>(i + 2);
        if (!logger.enqueue(rec)) {
            ++dropped_local;
        }
    }
    const auto elapsed_ms = duration_cast<milliseconds>(steady_clock::now() - t0).count();
    CHECK(elapsed_ms < 50);
    CHECK(dropped_local >= 64);
    CHECK(logger.dropped_count() == dropped_local);

    // 3. Release the gated sink, flush, confirm sink ran on a DIFFERENT thread
    //    and emitted the dropped-event warning, then confirm recovery.
    bsink.release.store(true, std::memory_order_release);
    logger.flush();
    CHECK(bsink.sink_tid != std::thread::id{});
    CHECK(bsink.sink_tid != std::this_thread::get_id());
    CHECK(bsink.saw_drop_warn.load(std::memory_order_acquire));

    const int before_recovery = bsink.line_count.load(std::memory_order_relaxed);
    CHECK(logger.enqueue(rec));
    logger.flush();
    CHECK(bsink.line_count.load(std::memory_order_relaxed) == before_recovery + 1);

    logger.shutdown();
}

void test_stream_and_decorator_options(gruagach::Collector& gc) {
    std::FILE* tmp = std::tmpfile();
    CHECK(tmp != nullptr);

    gruagach::CollectorConfig cfg = gc.config();
    cfg.log.level = gruagach::GcLogLevel::Info;
    cfg.log.sink = nullptr;
    cfg.log.sink_user_data = nullptr;
    cfg.log.stream = tmp;
    cfg.log.show_uptime = false;
    cfg.log.show_tags = false;
    gc.configure(cfg);

    alloc_garbage(4);
    scrub_stack();
    (void)gc.collect();
    gc.flush_logs();

    std::fflush(tmp);
    const long size = std::ftell(tmp);
    CHECK(size > 0);
    std::rewind(tmp);
    std::string content(static_cast<std::size_t>(size), '\0');
    const std::size_t got = std::fread(content.data(), 1, content.size(), tmp);
    std::fclose(tmp);
    CHECK(got > 0);

    CHECK(content.find("GC(") == 0);
    CHECK(content.find("[info ]") == std::string::npos);
    CHECK(content.find("Pause Snapshot (Sync Collect)") != std::string::npos);
}

}  // namespace

int main() {
    test_env_parsing_and_byte_formatting();

    auto& gc = gruagach::Collector::instance();
    CaptureSink sink;

    test_off_emits_nothing(gc, sink);
    test_info_sync_logging(gc, sink);
    test_debug_trace_generational_promotion(gc, sink);
    test_async_and_drain_logging(gc, sink);
    test_stream_and_decorator_options(gc);
    test_non_blocking_slow_sink_and_overflow_drop();

    // Restore silent default before process exit.
    gruagach::CollectorConfig clean = gc.config();
    clean.log.level = gruagach::GcLogLevel::Off;
    clean.log.stream = nullptr;
    clean.log.sink = nullptr;
    clean.log.sink_user_data = nullptr;
    gc.configure(clean);

    std::printf("test_gc_logging: ALL PASSED\n");
    return 0;
}
