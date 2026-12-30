#include "gruagach/memory_pressure.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/task_info.h>
#include <sys/sysctl.h>
#include <unistd.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace gruagach {

const char* memory_pressure_level_name(MemoryPressureLevel level) noexcept {
    switch (level) {
        case MemoryPressureLevel::Warning:
            return "warning";
        case MemoryPressureLevel::Critical:
            return "critical";
        case MemoryPressureLevel::Normal:
        default:
            return "normal";
    }
}

namespace {

MemoryPressureLevel max_pressure(MemoryPressureLevel a, MemoryPressureLevel b) noexcept {
    return static_cast<std::uint8_t>(a) >= static_cast<std::uint8_t>(b) ? a : b;
}

MemoryPressureLevel level_from_avail_percent(std::uint32_t avail_pct,
                                             const MemoryPressureThresholds& t) noexcept {
    if (avail_pct <= t.critical_avail_percent) {
        return MemoryPressureLevel::Critical;
    }
    if (avail_pct <= t.warning_avail_percent) {
        return MemoryPressureLevel::Warning;
    }
    return MemoryPressureLevel::Normal;
}

#if defined(__linux__)

std::size_t read_file_stack(const char* path, char* buf, std::size_t cap) noexcept {
    if (cap < 2) {
        return 0;
    }
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    std::size_t total = 0;
    while (total + 1 < cap) {
        const ssize_t n = read(fd, buf + total, cap - 1 - total);
        if (n > 0) {
            total += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(fd);
    buf[total] = '\0';
    return total;
}

bool parse_u64_prefix(const char* s, std::uint64_t& out) noexcept {
    while (*s == ' ' || *s == '\t') {
        ++s;
    }
    if (*s < '0' || *s > '9') {
        return false;
    }
    std::uint64_t val = 0;
    while (*s >= '0' && *s <= '9') {
        const std::uint64_t digit = static_cast<std::uint64_t>(*s - '0');
        if (val > (~std::uint64_t{0} - digit) / 10) {
            val = ~std::uint64_t{0};
            break;
        }
        val = val * 10 + digit;
        ++s;
    }
    out = val;
    return true;
}

bool parse_double_prefix(const char* s, double& out) noexcept {
    while (*s == ' ' || *s == '\t') {
        ++s;
    }
    if (*s < '0' || *s > '9') {
        return false;
    }
    double val = 0.0;
    while (*s >= '0' && *s <= '9') {
        val = val * 10.0 + static_cast<double>(*s - '0');
        ++s;
    }
    if (*s == '.') {
        ++s;
        double scale = 0.1;
        while (*s >= '0' && *s <= '9') {
            val += static_cast<double>(*s - '0') * scale;
            scale *= 0.1;
            ++s;
        }
    }
    out = val;
    return true;
}

bool parse_meminfo_kb(const char* buf, const char* key, std::uint64_t& out_bytes) noexcept {
    const std::size_t key_len = std::strlen(key);
    const char* p = buf;
    while (*p != '\0') {
        if (std::strncmp(p, key, key_len) == 0) {
            std::uint64_t kb = 0;
            if (parse_u64_prefix(p + key_len, kb)) {
                out_bytes = kb <= (~std::uint64_t{0} / 1024ULL) ? (kb * 1024ULL) : ~std::uint64_t{0};
                return true;
            }
            return false;
        }
        while (*p != '\0' && *p != '\n') {
            ++p;
        }
        if (*p == '\n') {
            ++p;
        }
    }
    return false;
}

bool read_cgroup_limit_usage(const char* limit_path,
                             const char* usage_path,
                             std::uint64_t& out_limit,
                             std::uint64_t& out_usage) noexcept {
    char lim_buf[64]{};
    char use_buf[64]{};
    if (read_file_stack(limit_path, lim_buf, sizeof(lim_buf)) == 0) {
        return false;
    }
    if (std::strncmp(lim_buf, "max", 3) == 0) {
        return false;
    }
    std::uint64_t limit = 0;
    if (!parse_u64_prefix(lim_buf, limit)) {
        return false;
    }
    // Treat unrealistically huge cgroup v1 sentinel limits (>= 1 EiB) as unlimited.
    constexpr std::uint64_t kMaxRealisticLimit = std::uint64_t{1} << 60;
    if (limit == 0 || limit >= kMaxRealisticLimit) {
        return false;
    }
    if (read_file_stack(usage_path, use_buf, sizeof(use_buf)) == 0) {
        return false;
    }
    std::uint64_t usage = 0;
    if (!parse_u64_prefix(use_buf, usage)) {
        return false;
    }
    out_limit = limit;
    out_usage = usage;
    return true;
}

MemoryPressureLevel read_psi_pressure(const char* path) noexcept {
    char buf[512]{};
    if (read_file_stack(path, buf, sizeof(buf)) == 0) {
        return MemoryPressureLevel::Normal;
    }
    const char* some = std::strstr(buf, "some ");
    if (some == nullptr) {
        return MemoryPressureLevel::Normal;
    }
    const char* avg10 = std::strstr(some, "avg10=");
    if (avg10 == nullptr) {
        return MemoryPressureLevel::Normal;
    }
    double pct = 0.0;
    if (!parse_double_prefix(avg10 + 6, pct)) {
        return MemoryPressureLevel::Normal;
    }
    if (pct >= 50.0) {
        return MemoryPressureLevel::Critical;
    }
    if (pct >= 15.0) {
        return MemoryPressureLevel::Warning;
    }
    return MemoryPressureLevel::Normal;
}

std::uint64_t read_linux_rss_bytes() noexcept {
    char buf[128]{};
    if (read_file_stack("/proc/self/statm", buf, sizeof(buf)) == 0) {
        return 0;
    }
    const char* p = buf;
    // Skip field 1 (virtual size).
    while (*p != '\0' && *p != ' ' && *p != '\t') {
        ++p;
    }
    std::uint64_t rss_pages = 0;
    if (!parse_u64_prefix(p, rss_pages)) {
        return 0;
    }
    const long ps = sysconf(_SC_PAGESIZE);
    const std::uint64_t page_size = ps > 0 ? static_cast<std::uint64_t>(ps) : 4096ULL;
    return rss_pages * page_size;
}

#endif  // __linux__

}  // namespace

MemoryPressureSnapshot query_os_memory_pressure(MemoryPressureThresholds thresholds) noexcept {
    MemoryPressureSnapshot snap{};
    MemoryPressureLevel kernel_level = MemoryPressureLevel::Normal;

#if defined(__APPLE__)
    std::uint64_t mem_total = 0;
    std::size_t len = sizeof(mem_total);
    if (sysctlbyname("hw.memsize", &mem_total, &len, nullptr, 0) == 0 && mem_total > 0) {
        snap.total_bytes = mem_total;
    }

    int vm_pressure = 0;
    len = sizeof(vm_pressure);
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &vm_pressure, &len, nullptr, 0) == 0) {
        // Darwin NOTE_VM_PRESSURE_* levels: 1=Normal, 2=Warning, 4=Critical.
        if (vm_pressure >= 4) {
            kernel_level = MemoryPressureLevel::Critical;
        } else if (vm_pressure >= 2) {
            kernel_level = MemoryPressureLevel::Warning;
        }
    }

    vm_size_t page_size = 0;
    if (host_page_size(mach_host_self(), &page_size) != KERN_SUCCESS || page_size == 0) {
        const long ps = sysconf(_SC_PAGESIZE);
        page_size = ps > 0 ? static_cast<vm_size_t>(ps) : 4096u;
    }

    vm_statistics64_data_t vm_stat{};
    mach_msg_type_number_t stat_count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(),
                          HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&vm_stat),
                          &stat_count) == KERN_SUCCESS) {
        const std::uint64_t avail_pages =
            static_cast<std::uint64_t>(vm_stat.free_count) +
            static_cast<std::uint64_t>(vm_stat.inactive_count) +
            static_cast<std::uint64_t>(vm_stat.speculative_count) +
            static_cast<std::uint64_t>(vm_stat.purgeable_count);
        const std::uint64_t avail_bytes = avail_pages * static_cast<std::uint64_t>(page_size);
        snap.available_bytes =
            (snap.total_bytes > 0) ? std::min(avail_bytes, snap.total_bytes) : avail_bytes;
    }

    task_vm_info_data_t task_vm{};
    mach_msg_type_number_t task_count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(),
                  TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&task_vm),
                  &task_count) == KERN_SUCCESS &&
        task_vm.phys_footprint > 0) {
        snap.process_rss_bytes = static_cast<std::uint64_t>(task_vm.phys_footprint);
    } else {
        mach_task_basic_info_data_t basic{};
        mach_msg_type_number_t basic_count = MACH_TASK_BASIC_INFO_COUNT;
        if (task_info(mach_task_self(),
                      MACH_TASK_BASIC_INFO,
                      reinterpret_cast<task_info_t>(&basic),
                      &basic_count) == KERN_SUCCESS) {
            snap.process_rss_bytes = static_cast<std::uint64_t>(basic.resident_size);
        }
    }

#elif defined(__linux__)
    char meminfo[4096]{};
    if (read_file_stack("/proc/meminfo", meminfo, sizeof(meminfo)) > 0) {
        std::uint64_t total_bytes = 0;
        std::uint64_t avail_bytes = 0;
        (void)parse_meminfo_kb(meminfo, "MemTotal:", total_bytes);
        if (!parse_meminfo_kb(meminfo, "MemAvailable:", avail_bytes)) {
            std::uint64_t free_b = 0;
            std::uint64_t buf_b = 0;
            std::uint64_t cache_b = 0;
            (void)parse_meminfo_kb(meminfo, "MemFree:", free_b);
            (void)parse_meminfo_kb(meminfo, "Buffers:", buf_b);
            (void)parse_meminfo_kb(meminfo, "Cached:", cache_b);
            avail_bytes = free_b + buf_b + cache_b;
        }
        snap.total_bytes = total_bytes;
        snap.available_bytes = total_bytes > 0 ? std::min(avail_bytes, total_bytes) : avail_bytes;
    }

    // Container cgroup v2 (preferred) or cgroup v1 override when tighter than host RAM.
    std::uint64_t cg_limit = 0;
    std::uint64_t cg_usage = 0;
    bool has_cg = read_cgroup_limit_usage("/sys/fs/cgroup/memory.max",
                                          "/sys/fs/cgroup/memory.current",
                                          cg_limit, cg_usage);
    if (!has_cg) {
        has_cg = read_cgroup_limit_usage("/sys/fs/cgroup/memory/memory.limit_in_bytes",
                                         "/sys/fs/cgroup/memory/memory.usage_in_bytes",
                                         cg_limit, cg_usage);
    }
    if (has_cg && (snap.total_bytes == 0 || cg_limit < snap.total_bytes)) {
        snap.cgroup_limited = true;
        snap.total_bytes = cg_limit;
        snap.available_bytes = (cg_limit > cg_usage) ? (cg_limit - cg_usage) : 0;
    }

    kernel_level = max_pressure(kernel_level, read_psi_pressure("/sys/fs/cgroup/memory.pressure"));
    if (kernel_level == MemoryPressureLevel::Normal) {
        kernel_level = max_pressure(kernel_level, read_psi_pressure("/proc/pressure/memory"));
    }

    snap.process_rss_bytes = read_linux_rss_bytes();

#elif defined(_WIN32)
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        snap.total_bytes = static_cast<std::uint64_t>(mem.ullTotalPhys);
        snap.available_bytes = static_cast<std::uint64_t>(mem.ullAvailPhys);
    }

    struct MiniProcessMemoryCounters {
        DWORD cb;
        DWORD PageFaultCount;
        SIZE_T PeakWorkingSetSize;
        SIZE_T WorkingSetSize;
        SIZE_T QuotaPeakPagedPoolUsage;
        SIZE_T QuotaPagedPoolUsage;
        SIZE_T QuotaPeakNonPagedPoolUsage;
        SIZE_T QuotaNonPagedPoolUsage;
        SIZE_T PagefileUsage;
        SIZE_T PeakPagefileUsage;
    };
    using GetProcMemInfoFn = BOOL(WINAPI*)(HANDLE, MiniProcessMemoryCounters*, DWORD);

    static const GetProcMemInfoFn get_mem_info = []() noexcept -> GetProcMemInfoFn {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32 != nullptr) {
            void* raw = reinterpret_cast<void*>(
                GetProcAddress(k32, "K32GetProcessMemoryInfo"));
            if (raw != nullptr) {
                return reinterpret_cast<GetProcMemInfoFn>(raw);
            }
        }
        HMODULE psapi = LoadLibraryW(L"psapi.dll");
        if (psapi != nullptr) {
            void* raw = reinterpret_cast<void*>(
                GetProcAddress(psapi, "GetProcessMemoryInfo"));
            return reinterpret_cast<GetProcMemInfoFn>(raw);
        }
        return nullptr;
    }();

    if (get_mem_info != nullptr) {
        MiniProcessMemoryCounters pmc{};
        pmc.cb = sizeof(pmc);
        if (get_mem_info(GetCurrentProcess(), &pmc, sizeof(pmc))) {
            snap.process_rss_bytes = static_cast<std::uint64_t>(pmc.WorkingSetSize);
        }
    }

    HANDLE low_mem = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    if (low_mem != nullptr) {
        BOOL is_low = FALSE;
        if (QueryMemoryResourceNotification(low_mem, &is_low) && is_low) {
            kernel_level = MemoryPressureLevel::Warning;
        }
        CloseHandle(low_mem);
    }
#endif

    if (snap.total_bytes > 0) {
        snap.valid = true;
        const std::uint64_t capped_avail = std::min(snap.available_bytes, snap.total_bytes);
        snap.available_bytes = capped_avail;
        const std::uint64_t pct = (capped_avail * 100ULL) / snap.total_bytes;
        snap.available_percent = static_cast<std::uint32_t>(std::min<std::uint64_t>(pct, 100ULL));
        snap.level = max_pressure(kernel_level,
                                  level_from_avail_percent(snap.available_percent, thresholds));
    } else {
        snap.available_percent = 100;
        snap.level = kernel_level;
        snap.valid = false;
    }

    return snap;
}

}  // namespace gruagach
