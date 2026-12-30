#include "gruagach/gc_log.hpp"
#include "gruagach/thread_snapshot.hpp"

#include <cctype>
#include <cstdarg>
#include <cstring>
#include <new>

namespace gruagach {

namespace {

bool equals_ignore_case(const char* a, const char* b) noexcept {
    while (*a != '\0' && *b != '\0') {
        const auto ca = static_cast<unsigned char>(*a);
        const auto cb = static_cast<unsigned char>(*b);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

const char* level_name(GcLogLevel level) noexcept {
    switch (level) {
        case GcLogLevel::Info:
            return "info";
        case GcLogLevel::Debug:
            return "debug";
        case GcLogLevel::Trace:
            return "trace";
        case GcLogLevel::Off:
        default:
            return "off";
    }
}

void write_log_line(const GcLogConfig& cfg, const char* line, std::size_t len) noexcept {
    if (cfg.sink != nullptr) {
        cfg.sink(line, len, cfg.sink_user_data);
        return;
    }
    std::FILE* out = (cfg.stream != nullptr) ? cfg.stream : stderr;
    (void)std::fwrite(line, 1, len, out);
    (void)std::fflush(out);
}

void emit_formatted(const GcLogConfig& cfg,
                    GcLogLevel msg_level,
                    const char* level_override,
                    const char* tags,
                    std::uint64_t uptime_us,
                    bool has_cycle_id,
                    std::uint64_t cycle_id,
                    const char* fmt,
                    ...) noexcept {
    if (level_override == nullptr &&
        static_cast<std::uint8_t>(cfg.level) < static_cast<std::uint8_t>(msg_level)) {
        return;
    }

    char buf[512];
    std::size_t pos = 0;

    auto append_fmt = [&](const char* f, ...) noexcept {
        if (pos >= sizeof(buf)) {
            return;
        }
        va_list ap;
        va_start(ap, f);
        const int n = std::vsnprintf(buf + pos, sizeof(buf) - pos, f, ap);
        va_end(ap);
        if (n > 0) {
            const std::size_t avail = sizeof(buf) - pos - 1;
            const auto add = static_cast<std::size_t>(n);
            pos += (add < avail) ? add : avail;
        }
    };

    if (cfg.show_uptime) {
        const double sec = static_cast<double>(uptime_us) / 1'000'000.0;
        append_fmt("[%7.3fs]", sec);
    }
    if (cfg.show_tags) {
        const char* lvl_str = (level_override != nullptr) ? level_override : level_name(msg_level);
        append_fmt("[%-5s][%-10s]", lvl_str, tags);
    }
    if (cfg.show_uptime || cfg.show_tags) {
        append_fmt(" ");
    }
    if (has_cycle_id) {
        append_fmt("GC(%llu) ", static_cast<unsigned long long>(cycle_id));
    }

    if (pos < sizeof(buf) - 1) {
        va_list ap;
        va_start(ap, fmt);
        const int n = std::vsnprintf(buf + pos, sizeof(buf) - pos, fmt, ap);
        va_end(ap);
        if (n > 0) {
            const std::size_t avail = sizeof(buf) - pos - 1;
            const auto add = static_cast<std::size_t>(n);
            pos += (add < avail) ? add : avail;
        }
    }

    if (pos < sizeof(buf) - 1) {
        buf[pos++] = '\n';
        buf[pos] = '\0';
    } else {
        buf[sizeof(buf) - 2] = '\n';
        buf[sizeof(buf) - 1] = '\0';
        pos = sizeof(buf) - 1;
    }

    write_log_line(cfg, buf, pos);
}

double us_to_ms(std::uint64_t us) noexcept {
    return static_cast<double>(us) / 1000.0;
}

}  // namespace

GcLogLevel parse_gc_log_level_env(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return GcLogLevel::Off;
    }
    if (equals_ignore_case(value, "off") || equals_ignore_case(value, "0")) {
        return GcLogLevel::Off;
    }
    if (equals_ignore_case(value, "1") || equals_ignore_case(value, "info") ||
        equals_ignore_case(value, "gc")) {
        return GcLogLevel::Info;
    }
    if (equals_ignore_case(value, "debug") || equals_ignore_case(value, "gc*")) {
        return GcLogLevel::Debug;
    }
    if (equals_ignore_case(value, "trace") || equals_ignore_case(value, "gc+age=trace")) {
        return GcLogLevel::Trace;
    }
    return GcLogLevel::Off;
}

void format_gc_bytes(std::size_t bytes, char* out, std::size_t cap) noexcept {
    if (out == nullptr || cap == 0) {
        return;
    }
    constexpr std::size_t kKiB = 1024ULL;
    constexpr std::size_t kMiB = 1024ULL * kKiB;
    constexpr std::size_t kGiB = 1024ULL * kMiB;

    if (bytes == 0) {
        std::snprintf(out, cap, "0K");
    } else if (bytes >= kGiB && (bytes % kGiB) == 0) {
        std::snprintf(out, cap, "%zuG", bytes / kGiB);
    } else if (bytes >= kGiB) {
        std::snprintf(out, cap, "%.1fG", static_cast<double>(bytes) / static_cast<double>(kGiB));
    } else if (bytes >= kMiB && (bytes % kMiB) == 0) {
        std::snprintf(out, cap, "%zuM", bytes / kMiB);
    } else if (bytes >= kMiB) {
        std::snprintf(out, cap, "%.1fM", static_cast<double>(bytes) / static_cast<double>(kMiB));
    } else if (bytes >= kKiB) {
        std::snprintf(out, cap, "%zuK", (bytes + kKiB - 1) / kKiB);
    } else {
        std::snprintf(out, cap, "%zuB", bytes);
    }
}

const char* gc_trigger_cause_name(GcTriggerCause cause) noexcept {
    switch (cause) {
        case GcTriggerCause::ManualSync:
            return "Sync Collect";
        case GcTriggerCause::ManualAsync:
            return "Async Collect";
        case GcTriggerCause::HeapThreshold:
            return "Auto Heap Threshold";
        case GcTriggerCause::AllocRate:
            return "Auto Alloc Rate";
        case GcTriggerCause::SoftMemoryLimit:
            return "Auto Soft Limit";
        case GcTriggerCause::OsMemoryPressure:
            return "OS Memory Pressure";
        case GcTriggerCause::OomFallback:
            return "OOM Recovery";
        case GcTriggerCause::PeriodicTimer:
            return "Auto Periodic";
        default:
            return "Collect";
    }
}

void log_pause_snapshot(const GcLogConfig& cfg, const GcLogPauseEvent& ev) noexcept {
    if (cfg.level == GcLogLevel::Off) {
        return;
    }
    const char* cause = gc_trigger_cause_name(ev.cause);

    if (static_cast<std::uint8_t>(cfg.level) >= static_cast<std::uint8_t>(GcLogLevel::Debug)) {
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,start", ev.uptime_us, true, ev.cycle_id,
                       "Pause Snapshot (%s)", cause);
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,phases", ev.uptime_us, true, ev.cycle_id,
                       "Suspend & Root Snapshot: %.3fms (threads=%zu)",
                       us_to_ms(ev.suspend_us), ev.threads_snapshotted);
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,phases", ev.uptime_us, true, ev.cycle_id,
                       "Intake Adopt & Fork: %.3fms (adopted=%zu)",
                       us_to_ms(ev.fork_us), ev.adopted_objects);
    }

    emit_formatted(cfg, GcLogLevel::Info, nullptr, "gc", ev.uptime_us, true, ev.cycle_id,
                   "Pause Snapshot (%s) %.3fms", cause, us_to_ms(ev.stw_pause_us));
}

void log_concurrent_trace(const GcLogConfig& cfg, const GcLogTraceEvent& ev) noexcept {
    if (cfg.level == GcLogLevel::Off) {
        return;
    }

    if (static_cast<std::uint8_t>(cfg.level) >= static_cast<std::uint8_t>(GcLogLevel::Debug)) {
        char e_b[32], e_a[32], s_b[32], s_a[32], o_b[32], o_a[32], p_b[32];
        format_gc_bytes(ev.eden.before_bytes, e_b, sizeof(e_b));
        format_gc_bytes(ev.eden.after_bytes, e_a, sizeof(e_a));
        format_gc_bytes(ev.survivor.before_bytes, s_b, sizeof(s_b));
        format_gc_bytes(ev.survivor.after_bytes, s_a, sizeof(s_a));
        format_gc_bytes(ev.old_gen.before_bytes, o_b, sizeof(o_b));
        format_gc_bytes(ev.old_gen.after_bytes, o_a, sizeof(o_a));
        format_gc_bytes(ev.promoted_bytes, p_b, sizeof(p_b));

        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,phases", ev.uptime_us, true, ev.cycle_id,
                       "Concurrent Trace: %.3fms (collected=%zu)",
                       us_to_ms(ev.trace_time_us), ev.collected_objects);
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,heap", ev.uptime_us, true, ev.cycle_id,
                       "Eden: %s(%zu)->%s(%zu)",
                       e_b, ev.eden.before_objects, e_a, ev.eden.after_objects);
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,heap", ev.uptime_us, true, ev.cycle_id,
                       "Survivor: %s(%zu)->%s(%zu) (promoted=%zu/%s)",
                       s_b, ev.survivor.before_objects, s_a, ev.survivor.after_objects,
                       ev.promoted_objects, p_b);
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,heap", ev.uptime_us, true, ev.cycle_id,
                       "Old: %s(%zu)->%s(%zu)",
                       o_b, ev.old_gen.before_objects, o_a, ev.old_gen.after_objects);
    }

    if (static_cast<std::uint8_t>(cfg.level) >= static_cast<std::uint8_t>(GcLogLevel::Trace)) {
        emit_formatted(cfg, GcLogLevel::Trace, nullptr, "gc,age", ev.uptime_us, true, ev.cycle_id,
                       "Desired tenuring threshold: %u",
                       static_cast<unsigned>(ev.tenuring_threshold));
        std::size_t running_bytes = 0;
        for (std::size_t age = 0; age < kGcAgeBuckets; ++age) {
            if (ev.age_objects[age] == 0) {
                continue;
            }
            running_bytes += ev.age_bytes[age];
            char age_b[32], total_b[32];
            format_gc_bytes(ev.age_bytes[age], age_b, sizeof(age_b));
            format_gc_bytes(running_bytes, total_b, sizeof(total_b));
            emit_formatted(cfg, GcLogLevel::Trace, nullptr, "gc,age", ev.uptime_us, true, ev.cycle_id,
                           "- age %2zu: %10s (%zu objs), %10s total",
                           age, age_b, ev.age_objects[age], total_b);
        }
    }

    emit_formatted(cfg, GcLogLevel::Info, nullptr, "gc", ev.uptime_us, true, ev.cycle_id,
                   "Concurrent Trace (pid=%lld) %.3fms",
                   static_cast<long long>(ev.child_pid), us_to_ms(ev.trace_time_us));
}

void log_delete_dispatch(const GcLogConfig& cfg, const GcLogDispatchEvent& ev) noexcept {
    if (cfg.level == GcLogLevel::Off) {
        return;
    }

    if (static_cast<std::uint8_t>(cfg.level) >= static_cast<std::uint8_t>(GcLogLevel::Debug)) {
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,phases", ev.uptime_us, true, ev.cycle_id,
                       "Main-Process Delete Dispatch: %.3fms (deleted=%zu)",
                       us_to_ms(ev.delete_time_us), ev.deleted_objects);
    }

    if (ev.is_cycle_complete) {
        char hb[32], ha[32];
        format_gc_bytes(ev.heap_before_bytes, hb, sizeof(hb));
        format_gc_bytes(ev.heap_after_bytes, ha, sizeof(ha));
        emit_formatted(cfg, GcLogLevel::Info, nullptr, "gc", ev.uptime_us, true, ev.cycle_id,
                       "Cycle Complete %s->%s (collected=%zu, live=%zu, stw=%.3fms, "
                       "delete=%.3fms, total=%.3fms)",
                       hb, ha, ev.deleted_objects, ev.live_objects,
                       us_to_ms(ev.stw_pause_us), us_to_ms(ev.delete_time_us),
                       us_to_ms(ev.total_time_us));
    } else {
        emit_formatted(cfg, GcLogLevel::Info, nullptr, "gc", ev.uptime_us, true, ev.cycle_id,
                       "Delete Dispatch (deleted=%zu, live=%zu) %.3fms",
                       ev.deleted_objects, ev.live_objects, us_to_ms(ev.delete_time_us));
    }
}

void log_full_drain(const GcLogConfig& cfg, const GcLogDrainEvent& ev) noexcept {
    if (cfg.level == GcLogLevel::Off) {
        return;
    }
    const char* reason = ev.is_exit ? "Exit Drain" : "Drain All";

    if (static_cast<std::uint8_t>(cfg.level) >= static_cast<std::uint8_t>(GcLogLevel::Debug)) {
        char e_b[32], s_b[32], o_b[32];
        format_gc_bytes(ev.eden.before_bytes, e_b, sizeof(e_b));
        format_gc_bytes(ev.survivor.before_bytes, s_b, sizeof(s_b));
        format_gc_bytes(ev.old_gen.before_bytes, o_b, sizeof(o_b));

        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,heap", ev.uptime_us, true, ev.cycle_id,
                       "Eden: %s(%zu)->0K(0)", e_b, ev.eden.before_objects);
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,heap", ev.uptime_us, true, ev.cycle_id,
                       "Survivor: %s(%zu)->0K(0)", s_b, ev.survivor.before_objects);
        emit_formatted(cfg, GcLogLevel::Debug, nullptr, "gc,heap", ev.uptime_us, true, ev.cycle_id,
                       "Old: %s(%zu)->0K(0)", o_b, ev.old_gen.before_objects);
    }

    char hb[32];
    format_gc_bytes(ev.heap_before_bytes, hb, sizeof(hb));
    emit_formatted(cfg, GcLogLevel::Info, nullptr, "gc", ev.uptime_us, true, ev.cycle_id,
                   "Pause Full (%s) %s->0K (drained=%zu) %.3fms",
                   reason, hb, ev.drained_objects, us_to_ms(ev.drain_time_us));
}

void log_dropped_records(const GcLogConfig& cfg, std::uint64_t dropped_delta) noexcept {
    if (cfg.level == GcLogLevel::Off || dropped_delta == 0) {
        return;
    }
    emit_formatted(cfg, GcLogLevel::Info, "warn", "gc", 0, false, 0,
                   "Dropped %llu GC log event(s) (async ring full)",
                   static_cast<unsigned long long>(dropped_delta));
}

// ---------- AsyncGcLogger (lock-free Vyukov ring + background worker) ----------

AsyncGcLogger::~AsyncGcLogger() noexcept {
    shutdown();
}

void AsyncGcLogger::ensure_started_locked() noexcept {
    if (started_.load(std::memory_order_relaxed)) {
        return;
    }
    slots_.reset(new (std::nothrow) Slot[kRingCapacity]);
    if (!slots_) {
        return;
    }
    for (std::size_t i = 0; i < kRingCapacity; ++i) {
        slots_[i].seq.store(i, std::memory_order_relaxed);
    }
    enqueue_pos_.store(0, std::memory_order_relaxed);
    completed_pos_.store(0, std::memory_order_relaxed);
    stopping_.store(false, std::memory_order_relaxed);
    consumer_sleeping_.store(false, std::memory_order_relaxed);
    started_.store(true, std::memory_order_release);

    worker_ = std::thread([this]() noexcept {
        worker_tid_.store(std::this_thread::get_id(), std::memory_order_release);
        worker_loop();
        worker_tid_.store(std::thread::id{}, std::memory_order_release);
    });
}

void AsyncGcLogger::configure(const GcLogConfig& cfg) noexcept {
    std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);

    // Drain queued events against the previous sink/stream before swapping it so
    // callers may safely close old FILE* handles immediately after configure().
    if (started_.load(std::memory_order_acquire) &&
        std::this_thread::get_id() != worker_tid_.load(std::memory_order_acquire)) {
        const std::size_t target = enqueue_pos_.load(std::memory_order_acquire);
        for (;;) {
            const std::size_t done = completed_pos_.load(std::memory_order_acquire);
            if (done >= target) {
                break;
            }
            completed_pos_.wait(done, std::memory_order_acquire);
        }
    }

    {
        std::lock_guard<std::mutex> cfg_lock(config_mutex_);
        active_cfg_ = cfg;
    }
    tenuring_threshold_.store(cfg.tenuring_threshold, std::memory_order_relaxed);

    if (cfg.level != GcLogLevel::Off) {
        ensure_started_locked();
        if (started_.load(std::memory_order_acquire)) {
            level_.store(cfg.level, std::memory_order_release);
        }
    } else {
        level_.store(GcLogLevel::Off, std::memory_order_release);
    }
}

void AsyncGcLogger::set_level(GcLogLevel level) noexcept {
    std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
    {
        std::lock_guard<std::mutex> cfg_lock(config_mutex_);
        active_cfg_.level = level;
    }
    if (level != GcLogLevel::Off) {
        ensure_started_locked();
        if (started_.load(std::memory_order_acquire)) {
            level_.store(level, std::memory_order_release);
        }
    } else {
        level_.store(GcLogLevel::Off, std::memory_order_release);
    }
}

void AsyncGcLogger::wake_consumer() noexcept {
    wake_seq_.fetch_add(1, std::memory_order_release);
    wake_seq_.notify_one();
}

bool AsyncGcLogger::enqueue(const GcLogRecord& rec) noexcept {
    if (level_.load(std::memory_order_relaxed) == GcLogLevel::Off ||
        !started_.load(std::memory_order_acquire) || !slots_) {
        return false;
    }

    std::size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
    Slot* slot = nullptr;
    for (;;) {
        slot = &slots_[pos & kRingMask];
        const std::size_t seq = slot->seq.load(std::memory_order_acquire);
        const auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);
        if (diff == 0) {
            if (enqueue_pos_.compare_exchange_weak(pos, pos + 1,
                                                   std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
                break;
            }
        } else if (diff < 0) {
            // Ring buffer is full: drop immediately without blocking the caller.
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        } else {
            pos = enqueue_pos_.load(std::memory_order_relaxed);
        }
    }

    slot->record = rec;
    slot->seq.store(pos + 1, std::memory_order_release);

    // Dekker fence matching the consumer's sleep handshake so no wakeup is lost.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (consumer_sleeping_.load(std::memory_order_relaxed)) {
        wake_consumer();
    }
    return true;
}

void AsyncGcLogger::flush() noexcept {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    if (std::this_thread::get_id() == worker_tid_.load(std::memory_order_acquire)) {
        return;
    }
    const std::size_t target = enqueue_pos_.load(std::memory_order_acquire);
    for (;;) {
        const std::size_t done = completed_pos_.load(std::memory_order_acquire);
        if (done >= target) {
            break;
        }
        completed_pos_.wait(done, std::memory_order_acquire);
    }
}

void AsyncGcLogger::shutdown() noexcept {
    std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
    if (!worker_.joinable()) {
        slots_.reset();
        started_.store(false, std::memory_order_release);
        return;
    }
    level_.store(GcLogLevel::Off, std::memory_order_release);
    stopping_.store(true, std::memory_order_release);
    wake_consumer();
    worker_.join();
    slots_.reset();
    started_.store(false, std::memory_order_release);
}

void AsyncGcLogger::emit_record(const GcLogConfig& cfg, const GcLogRecord& rec) noexcept {
    switch (rec.kind) {
        case GcLogEventKind::Pause:
            log_pause_snapshot(cfg, rec.pause);
            break;
        case GcLogEventKind::Trace:
            log_concurrent_trace(cfg, rec.trace);
            break;
        case GcLogEventKind::Dispatch:
            log_delete_dispatch(cfg, rec.dispatch);
            break;
        case GcLogEventKind::Drain:
            log_full_drain(cfg, rec.drain);
            break;
    }
}

void AsyncGcLogger::worker_loop() noexcept {
    struct StackRegGuard {
        StackRegGuard() noexcept { register_current_thread_stack(); }
        ~StackRegGuard() noexcept { unregister_current_thread_stack(); }
    } stack_reg_guard;

    std::size_t pos = 0;
    std::uint64_t reported_dropped = 0;

    for (;;) {
        Slot& slot = slots_[pos & kRingMask];
        const std::size_t seq = slot.seq.load(std::memory_order_acquire);
        const auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos + 1);

        if (diff == 0) {
            const GcLogRecord rec = slot.record;
            slot.seq.store(pos + kRingCapacity, std::memory_order_release);
            ++pos;

            GcLogConfig cfg{};
            {
                std::lock_guard<std::mutex> cfg_lock(config_mutex_);
                cfg = active_cfg_;
            }
            emit_record(cfg, rec);

            const std::uint64_t cur_dropped = dropped_.load(std::memory_order_relaxed);
            if (cur_dropped > reported_dropped) {
                const std::uint64_t delta = cur_dropped - reported_dropped;
                reported_dropped = cur_dropped;
                log_dropped_records(cfg, delta);
            }

            completed_pos_.store(pos, std::memory_order_release);
            completed_pos_.notify_all();
            continue;
        }

        const bool stop = stopping_.load(std::memory_order_acquire);
        if (stop) {
            if (pos >= enqueue_pos_.load(std::memory_order_acquire)) {
                const std::uint64_t cur_dropped = dropped_.load(std::memory_order_relaxed);
                if (cur_dropped > reported_dropped) {
                    GcLogConfig cfg{};
                    {
                        std::lock_guard<std::mutex> cfg_lock(config_mutex_);
                        cfg = active_cfg_;
                    }
                    log_dropped_records(cfg, cur_dropped - reported_dropped);
                }
                completed_pos_.store(pos, std::memory_order_release);
                completed_pos_.notify_all();
                break;
            }
            std::this_thread::yield();
            continue;
        }

        const std::uint32_t observed = wake_seq_.load(std::memory_order_relaxed);
        consumer_sleeping_.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        const std::size_t recheck = slot.seq.load(std::memory_order_acquire);
        if (recheck == pos + 1 || stopping_.load(std::memory_order_acquire)) {
            consumer_sleeping_.store(false, std::memory_order_relaxed);
            continue;
        }

        wake_seq_.wait(observed, std::memory_order_acquire);
        consumer_sleeping_.store(false, std::memory_order_relaxed);
    }
}

}  // namespace gruagach
