#pragma once

#include "gruagach/export.hpp"

#include <cstdint>

namespace gruagach {

enum class MemoryPressureLevel : std::uint8_t {
    Normal = 0,
    Warning = 1,
    Critical = 2,
};

struct MemoryPressureThresholds {
    std::uint32_t warning_avail_percent = 15;
    std::uint32_t critical_avail_percent = 5;
};

struct MemoryPressureSnapshot {
    MemoryPressureLevel level = MemoryPressureLevel::Normal;
    std::uint64_t total_bytes = 0;
    std::uint64_t available_bytes = 0;
    std::uint64_t process_rss_bytes = 0;
    std::uint32_t available_percent = 100;
    bool cgroup_limited = false;
    bool valid = false;
};

// Queries current OS (or container cgroup) memory pressure without heap allocation.
GRUAGACH_API MemoryPressureSnapshot query_os_memory_pressure(MemoryPressureThresholds thresholds = {}) noexcept;

GRUAGACH_API const char* memory_pressure_level_name(MemoryPressureLevel level) noexcept;

}  // namespace gruagach
