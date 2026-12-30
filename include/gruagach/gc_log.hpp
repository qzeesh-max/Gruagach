#pragma once

#include "gruagach/export.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>

namespace gruagach {

enum class GcLogLevel : std::uint8_t {
    Off = 0,
    Info = 1,
    Debug = 2,
    Trace = 3,
};

enum class GcTriggerCause : std::uint8_t {
    ManualSync = 0,
    ManualAsync = 1,
    HeapThreshold = 2,
    AllocRate = 3,
    SoftMemoryLimit = 4,
    OsMemoryPressure = 5,
    OomFallback = 6,
    PeriodicTimer = 7,
};

GRUAGACH_API const char* gc_trigger_cause_name(GcTriggerCause cause) noexcept;

using GcLogSink = void (*)(const char* line, std::size_t len, void* user_data) noexcept;

struct GcLogConfig {
    GcLogLevel level = GcLogLevel::Off;
    std::FILE* stream = nullptr;  // Defaults to stderr when sink == nullptr
    GcLogSink sink = nullptr;     // Optional custom sink callback
    void* sink_user_data = nullptr;
    bool show_uptime = true;      // [0.123s] uptime decorator
    bool show_tags = true;        // [info][gc,phases] tag decorators
    std::uint16_t tenuring_threshold = 4;
};

struct GenerationCounters {
    std::size_t before_objects = 0;
    std::size_t before_bytes = 0;
    std::size_t after_objects = 0;
    std::size_t after_bytes = 0;
};

inline constexpr std::size_t kGcAgeBuckets = 16;

struct GcLogPauseEvent {
    std::uint64_t cycle_id = 0;
    std::uint64_t uptime_us = 0;
    bool is_async = false;
    GcTriggerCause cause = GcTriggerCause::ManualSync;
    std::size_t threads_snapshotted = 0;
    std::size_t adopted_objects = 0;
    std::uint64_t suspend_us = 0;
    std::uint64_t fork_us = 0;
    std::uint64_t stw_pause_us = 0;
};

struct GcLogTraceEvent {
    std::uint64_t cycle_id = 0;
    std::uint64_t uptime_us = 0;
    std::int64_t child_pid = -1;
    std::uint16_t tenuring_threshold = 4;
    std::uint64_t trace_time_us = 0;
    std::size_t collected_objects = 0;
    std::size_t bytes_reclaimed = 0;
    std::size_t heap_before_bytes = 0;
    std::size_t heap_after_bytes = 0;
    std::size_t live_objects = 0;
    GenerationCounters eden{};
    GenerationCounters survivor{};
    GenerationCounters old_gen{};
    std::size_t promoted_objects = 0;
    std::size_t promoted_bytes = 0;
    std::array<std::size_t, kGcAgeBuckets> age_objects{};
    std::array<std::size_t, kGcAgeBuckets> age_bytes{};
};

struct GcLogDispatchEvent {
    std::uint64_t cycle_id = 0;
    std::uint64_t uptime_us = 0;
    bool is_cycle_complete = false;
    std::size_t deleted_objects = 0;
    std::size_t live_objects = 0;
    std::size_t heap_before_bytes = 0;
    std::size_t heap_after_bytes = 0;
    std::uint64_t stw_pause_us = 0;
    std::uint64_t delete_time_us = 0;
    std::uint64_t total_time_us = 0;
};

struct GcLogDrainEvent {
    std::uint64_t cycle_id = 0;
    std::uint64_t uptime_us = 0;
    bool is_exit = false;
    std::size_t drained_objects = 0;
    std::size_t heap_before_bytes = 0;
    std::uint64_t drain_time_us = 0;
    GenerationCounters eden{};
    GenerationCounters survivor{};
    GenerationCounters old_gen{};
};

enum class GcLogEventKind : std::uint8_t {
    Pause = 0,
    Trace = 1,
    Dispatch = 2,
    Drain = 3,
};

struct GcLogRecord {
    GcLogEventKind kind = GcLogEventKind::Pause;
    union {
        GcLogPauseEvent pause;
        GcLogTraceEvent trace;
        GcLogDispatchEvent dispatch;
        GcLogDrainEvent drain;
    };

    GcLogRecord() noexcept : pause{} {}
};

// Lock-free bounded Vyukov ring buffer + lazily started background formatter/I/O
// thread. Producers never lock, never allocate, never format strings, and never
// perform I/O; when the ring is full, events are dropped immediately and counted.
class GRUAGACH_API AsyncGcLogger {
public:
    static constexpr std::size_t kRingCapacity = 256;
    static constexpr std::size_t kRingMask = kRingCapacity - 1;
    static_assert((kRingCapacity & kRingMask) == 0, "kRingCapacity must be a power of 2");

    AsyncGcLogger() noexcept = default;
    ~AsyncGcLogger() noexcept;

    AsyncGcLogger(const AsyncGcLogger&) = delete;
    AsyncGcLogger& operator=(const AsyncGcLogger&) = delete;

    void configure(const GcLogConfig& cfg) noexcept;
    void set_level(GcLogLevel level) noexcept;

    [[nodiscard]] GcLogLevel level() const noexcept {
        return level_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint16_t tenuring_threshold() const noexcept {
        return tenuring_threshold_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t dropped_count() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }

    // Strictly non-blocking, lock-free enqueue. Returns false if logging is Off
    // or if the ring buffer is full (incrementing dropped_count()).
    bool enqueue(const GcLogRecord& rec) noexcept;

    // Blocks the caller until all records enqueued so far have been written.
    // Safe no-op if called before start or from the logger worker thread itself.
    void flush() noexcept;

    // Drains all queued records, stops and joins the worker thread, and frees
    // the ring buffer memory.
    void shutdown() noexcept;

private:
    struct alignas(64) Slot {
        std::atomic<std::size_t> seq{0};
        GcLogRecord record{};
    };

    void ensure_started_locked() noexcept;
    void wake_consumer() noexcept;
    void worker_loop() noexcept;
    void emit_record(const GcLogConfig& cfg, const GcLogRecord& rec) noexcept;

    alignas(64) std::atomic<GcLogLevel> level_{GcLogLevel::Off};
    std::atomic<std::uint16_t> tenuring_threshold_{4};
    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> consumer_sleeping_{false};
    std::atomic<std::uint32_t> wake_seq_{0};
    std::atomic<std::uint64_t> dropped_{0};

    alignas(64) std::atomic<std::size_t> enqueue_pos_{0};
    alignas(64) std::atomic<std::size_t> completed_pos_{0};

    std::unique_ptr<Slot[]> slots_{};

    std::mutex config_mutex_{};
    GcLogConfig active_cfg_{};

    std::mutex lifecycle_mutex_{};
    std::thread worker_{};
    std::atomic<std::thread::id> worker_tid_{};
};

// Parses GRUAGACH_GC_LOG values (case-insensitive):
//   "off" / "0" -> Off
//   "1" / "info" / "gc" -> Info
//   "debug" / "gc*" -> Debug
//   "trace" / "gc+age=trace" -> Trace
GRUAGACH_API GcLogLevel parse_gc_log_level_env(const char* value) noexcept;

// Formats bytes in compact HotSpot style (e.g., "0K", "512B", "4K", "2M", "1G").
GRUAGACH_API void format_gc_bytes(std::size_t bytes, char* out, std::size_t cap) noexcept;

// Zero-heap-allocation JVM HotSpot Unified Logging emitters.
// Typically called exclusively by AsyncGcLogger's background worker thread.
void log_pause_snapshot(const GcLogConfig& cfg, const GcLogPauseEvent& ev) noexcept;
void log_concurrent_trace(const GcLogConfig& cfg, const GcLogTraceEvent& ev) noexcept;
void log_delete_dispatch(const GcLogConfig& cfg, const GcLogDispatchEvent& ev) noexcept;
void log_full_drain(const GcLogConfig& cfg, const GcLogDrainEvent& ev) noexcept;
void log_dropped_records(const GcLogConfig& cfg, std::uint64_t dropped_delta) noexcept;

}  // namespace gruagach
