#include "gruagach/thread_snapshot.hpp"

#include <csetjmp>
#include <cstring>

#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#elif defined(__linux__)
#include <atomic>
#include <cerrno>
#include <climits>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <linux/futex.h>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace gruagach {

namespace {

#if defined(__APPLE__)
bool query_region_bounds(std::uintptr_t sp,
                         std::uintptr_t& out_lo,
                         std::uintptr_t& out_hi) noexcept {
    mach_vm_address_t addr = static_cast<mach_vm_address_t>(sp);
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object_name = MACH_PORT_NULL;

    const kern_return_t kr = mach_vm_region(
        mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
        reinterpret_cast<vm_region_info_t>(&info), &info_count, &object_name);
    if (object_name != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), object_name);
    }
    if (kr != KERN_SUCCESS || sp < addr || sp >= addr + size) {
        return false;
    }
    out_lo = static_cast<std::uintptr_t>(addr);
    out_hi = static_cast<std::uintptr_t>(addr + size);
    return true;
}

[[gnu::noinline]] void capture_self_snapshot(ThreadSnapshot& snap,
                                             std::uintptr_t self_sp_floor) noexcept {
    std::jmp_buf jb;
    if (setjmp(jb) != 0) {
        return;
    }
    // Keep jb materialized and prevent optimizer from dropping the spill.
    asm volatile("" : : "r"(&jb) : "memory");

    snap.sp = (self_sp_floor != 0) ? self_sp_floor : reinterpret_cast<std::uintptr_t>(&jb);
    snap.is_self = true;
    pthread_t self = pthread_self();
    void* stack_addr = pthread_get_stackaddr_np(self);
    const std::size_t stack_size = pthread_get_stacksize_np(self);
    snap.stack_hi = reinterpret_cast<std::uintptr_t>(stack_addr);
    snap.stack_lo = snap.stack_hi >= stack_size ? snap.stack_hi - stack_size : 0;

    constexpr std::size_t kWordBytes = sizeof(std::uint64_t);
    const std::size_t words = sizeof(jb) / kWordBytes;
    const std::size_t copy_words = words < kMaxSnapshotRegs ? words : kMaxSnapshotRegs;
    std::memcpy(snap.regs, jb, copy_words * kWordBytes);
    snap.reg_count = copy_words;
    snap.valid = (snap.stack_hi > snap.stack_lo);
}

void add_section(const struct mach_header_64* hdr,
                 const char* seg_name,
                 const char* sect_name,
                 MemoryRange* out,
                 std::size_t max_ranges,
                 std::size_t& count) noexcept {
    if (count >= max_ranges) {
        return;
    }
    unsigned long size = 0;
    const auto* ptr = getsectiondata(hdr, seg_name, sect_name, &size);
    if (ptr != nullptr && size > 0) {
        const auto start = reinterpret_cast<std::uintptr_t>(ptr);
        out[count++] = MemoryRange{start, start + size};
    }
}

#elif defined(__linux__)

int linux_suspend_signal() noexcept {
    return SIGRTMIN + 1;
}

std::atomic<SnapshotSession*> g_linux_session{nullptr};
std::atomic<std::size_t> g_linux_slot{0};
std::atomic<std::size_t> g_linux_acked{0};
std::atomic<std::uint32_t> g_linux_epoch_counter{0};
std::atomic<std::uint32_t> g_linux_active_epoch{0};
std::atomic<std::size_t> g_linux_active_handlers{0};
std::once_flag g_linux_handler_once;

long send_linux_suspend_signal(pid_t pid,
                               uid_t uid,
                               pid_t tid,
                               int sig,
                               std::uint32_t epoch) noexcept {
    siginfo_t si{};
    si.si_signo = sig;
    si.si_code = SI_QUEUE;
    si.si_pid = pid;
    si.si_uid = uid;
    si.si_value.sival_int = static_cast<int>(epoch);
    return syscall(SYS_rt_tgsigqueueinfo, pid, tid, sig, &si);
}

void release_linux_threads() noexcept {
    g_linux_active_epoch.store(0, std::memory_order_seq_cst);
    (void)syscall(SYS_futex, &g_linux_active_epoch, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
    while (g_linux_active_handlers.load(std::memory_order_seq_cst) != 0) {
        asm volatile("" ::: "memory");
    }
}

void linux_suspend_handler(int, siginfo_t* info, void* raw_ucontext) noexcept {
    const std::uint32_t sig_epoch =
        (info != nullptr && info->si_code == SI_QUEUE)
            ? static_cast<std::uint32_t>(info->si_value.sival_int)
            : g_linux_active_epoch.load(std::memory_order_acquire);

    g_linux_active_handlers.fetch_add(1, std::memory_order_seq_cst);
    if (sig_epoch == 0 ||
        g_linux_active_epoch.load(std::memory_order_seq_cst) != sig_epoch) {
        g_linux_active_handlers.fetch_sub(1, std::memory_order_release);
        return;
    }

    SnapshotSession* session = g_linux_session.load(std::memory_order_acquire);
    const std::size_t slot = g_linux_slot.fetch_add(1, std::memory_order_relaxed);

    if (session != nullptr && slot < kMaxSnapshotThreads && raw_ucontext != nullptr) {
        const auto* uc = static_cast<const ucontext_t*>(raw_ucontext);
        ThreadSnapshot& snap = session->snapshots[slot];
        snap = ThreadSnapshot{};
        snap.is_self = false;

#if defined(__aarch64__)
        snap.sp = static_cast<std::uintptr_t>(uc->uc_mcontext.sp);
        for (std::size_t r = 0; r < 31; ++r) {
            snap.regs[r] = static_cast<std::uint64_t>(uc->uc_mcontext.regs[r]);
        }
        snap.reg_count = 31;
        snap.valid = true;
#elif defined(__x86_64__)
        snap.sp = static_cast<std::uintptr_t>(uc->uc_mcontext.gregs[REG_RSP]);
        snap.regs[0] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RAX]);
        snap.regs[1] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RBX]);
        snap.regs[2] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RCX]);
        snap.regs[3] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RDX]);
        snap.regs[4] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RDI]);
        snap.regs[5] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RSI]);
        snap.regs[6] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RBP]);
        snap.regs[7] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_RSP]);
        snap.regs[8] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R8]);
        snap.regs[9] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R9]);
        snap.regs[10] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R10]);
        snap.regs[11] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R11]);
        snap.regs[12] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R12]);
        snap.regs[13] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R13]);
        snap.regs[14] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R14]);
        snap.regs[15] = static_cast<std::uint64_t>(uc->uc_mcontext.gregs[REG_R15]);
        snap.reg_count = 16;
        snap.valid = true;
#endif
    }

    g_linux_acked.fetch_add(1, std::memory_order_release);

    while (g_linux_active_epoch.load(std::memory_order_acquire) == sig_epoch) {
        (void)syscall(SYS_futex, &g_linux_active_epoch, FUTEX_WAIT_PRIVATE, sig_epoch, nullptr, nullptr, 0);
    }

    g_linux_active_handlers.fetch_sub(1, std::memory_order_release);
}

void install_linux_signal_handler() noexcept {
    std::call_once(g_linux_handler_once, []() noexcept {
        struct sigaction sa{};
        sa.sa_sigaction = &linux_suspend_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        (void)sigaction(linux_suspend_signal(), &sa, nullptr);
    });
}

bool parse_decimal_pid(const char* s, pid_t& out) noexcept {
    if (s == nullptr || s[0] < '0' || s[0] > '9') {
        return false;
    }
    std::uint64_t val = 0;
    for (std::size_t i = 0; s[i] != '\0'; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        val = val * 10 + static_cast<std::uint64_t>(s[i] - '0');
        if (val > static_cast<std::uint64_t>(INT_MAX)) {
            return false;
        }
    }
    out = static_cast<pid_t>(val);
    return out > 0;
}

std::size_t enumerate_peer_tids(pid_t self_tid, pid_t* out, std::size_t max_tids) noexcept {
    const int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }

    alignas(8) char buf[8192];
    std::size_t count = 0;

    for (;;) {
        const long nread = syscall(SYS_getdents64, fd, buf, sizeof(buf));
        if (nread <= 0) {
            break;
        }
        long pos = 0;
        while (pos < nread && count < max_tids) {
            // linux_dirent64 layout: u64 d_ino (0), s64 d_off (8), u16 d_reclen (16), u8 d_type (18), char d_name[] (19)
            std::uint16_t reclen = 0;
            std::memcpy(&reclen, buf + pos + 16, sizeof(reclen));
            if (reclen == 0) {
                break;
            }
            const char* name = buf + pos + 19;
            pid_t tid = 0;
            if (parse_decimal_pid(name, tid) && tid != self_tid) {
                out[count++] = tid;
            }
            pos += reclen;
        }
        if (count >= max_tids) {
            break;
        }
    }

    close(fd);
    return count;
}

bool tid_already_listed(const pid_t* tids, std::size_t count, pid_t tid) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if (tids[i] == tid) {
            return true;
        }
    }
    return false;
}

bool wait_for_acks(pid_t pid,
                   const pid_t* tids,
                   bool* alive,
                   std::size_t tid_count,
                   std::size_t& expected_acks) noexcept {
    std::size_t spins = 0;
    std::size_t wait_ticks = 0;
    while (g_linux_acked.load(std::memory_order_acquire) < expected_acks) {
        ++spins;
        if (spins >= 200) {
            struct timespec ts{0, 100000};  // 100 us
            nanosleep(&ts, nullptr);
            ++wait_ticks;
            // Re-check whether any signaled thread exited before handling the signal.
            for (std::size_t i = 0; i < tid_count; ++i) {
                if (!alive[i]) {
                    continue;
                }
                if (syscall(SYS_tgkill, pid, tids[i], 0) != 0 && errno == ESRCH) {
                    alive[i] = false;
                    if (expected_acks > 0) {
                        --expected_acks;
                    }
                }
            }
            if (wait_ticks >= 50) {
                return false;
            }
            spins = 0;
        }
    }
    return true;
}

bool parse_hex_value(const char*& p, const char* end, std::uintptr_t& out) noexcept {
    std::uintptr_t val = 0;
    bool any = false;
    while (p < end) {
        const char c = *p;
        std::uintptr_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<std::uintptr_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<std::uintptr_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<std::uintptr_t>(c - 'A' + 10);
        } else {
            break;
        }
        val = (val << 4) | digit;
        any = true;
        ++p;
    }
    out = val;
    return any;
}

struct alignas(64) LinuxStackCacheSlot {
    std::atomic<pid_t> tid{0};
    std::atomic<std::uintptr_t> stack_lo{0};
    std::atomic<std::uintptr_t> stack_hi{0};
};

constexpr std::size_t kLinuxStackCacheCap = kMaxSnapshotThreads * 2;
LinuxStackCacheSlot g_linux_stack_cache[kLinuxStackCacheCap]{};

bool lookup_cached_stack_linux(std::uintptr_t sp,
                               std::uintptr_t& out_lo,
                               std::uintptr_t& out_hi) noexcept {
    for (std::size_t i = 0; i < kLinuxStackCacheCap; ++i) {
        const pid_t tid = g_linux_stack_cache[i].tid.load(std::memory_order_acquire);
        if (tid <= 0) {
            continue;
        }
        const std::uintptr_t lo = g_linux_stack_cache[i].stack_lo.load(std::memory_order_relaxed);
        const std::uintptr_t hi = g_linux_stack_cache[i].stack_hi.load(std::memory_order_relaxed);
        if (hi > lo && sp >= lo && sp < hi) {
            out_lo = lo;
            out_hi = hi;
            return true;
        }
    }
    return false;
}

void resolve_all_stack_vmas(ThreadSnapshot* snaps, std::size_t count) noexcept {
    if (count == 0) {
        return;
    }

    bool resolved[kMaxSnapshotThreads]{};
    std::size_t remaining = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (snaps[i].valid && snaps[i].sp != 0) {
            std::uintptr_t lo = 0;
            std::uintptr_t hi = 0;
            if (lookup_cached_stack_linux(snaps[i].sp, lo, hi)) {
                snaps[i].stack_lo = lo;
                snaps[i].stack_hi = hi;
                resolved[i] = true;
            } else {
                ++remaining;
            }
        } else {
            snaps[i].valid = false;
            resolved[i] = true;
        }
    }
    if (remaining == 0) {
        return;
    }

    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        for (std::size_t i = 0; i < count; ++i) {
            if (!resolved[i]) {
                snaps[i].valid = false;
            }
        }
        return;
    }

    char buf[8192];
    std::size_t buffered = 0;

    auto process_line = [&](const char* line, std::size_t len) noexcept {
        const char* p = line;
        const char* end = line + len;
        std::uintptr_t lo = 0;
        std::uintptr_t hi = 0;
        if (!parse_hex_value(p, end, lo)) {
            return;
        }
        if (p >= end || *p != '-') {
            return;
        }
        ++p;
        if (!parse_hex_value(p, end, hi) || hi <= lo) {
            return;
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (resolved[i]) {
                continue;
            }
            if (snaps[i].sp >= lo && snaps[i].sp < hi) {
                snaps[i].stack_lo = lo;
                snaps[i].stack_hi = hi;
                resolved[i] = true;
                --remaining;
            }
        }
    };

    for (;;) {
        const ssize_t nread = read(fd, buf + buffered, sizeof(buf) - buffered);
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (nread == 0) {
            if (buffered > 0) {
                process_line(buf, buffered);
            }
            break;
        }

        const std::size_t total = buffered + static_cast<std::size_t>(nread);
        std::size_t line_start = 0;
        for (std::size_t i = 0; i < total; ++i) {
            if (buf[i] == '\n') {
                process_line(buf + line_start, i - line_start);
                line_start = i + 1;
                if (remaining == 0) {
                    close(fd);
                    return;
                }
            }
        }

        buffered = total - line_start;
        if (buffered > 0 && line_start > 0) {
            std::memmove(buf, buf + line_start, buffered);
        } else if (buffered == sizeof(buf)) {
            // Line longer than buffer; discard remainder of this long line.
            buffered = 0;
        }
    }

    close(fd);
    for (std::size_t i = 0; i < count; ++i) {
        if (!resolved[i]) {
            snaps[i].valid = false;
        }
    }
}

[[gnu::noinline]] void capture_self_snapshot_linux(ThreadSnapshot& snap,
                                                   std::uintptr_t self_sp_floor) noexcept {
    volatile std::uintptr_t floor_copy = self_sp_floor;
    std::jmp_buf jb;
    if (setjmp(jb) != 0) {
        return;
    }
    asm volatile("" : : "r"(&jb) : "memory");

    const std::uintptr_t saved_floor = floor_copy;
    snap.sp = (saved_floor != 0) ? saved_floor : reinterpret_cast<std::uintptr_t>(&jb);
    snap.is_self = true;

    constexpr std::size_t kWordBytes = sizeof(std::uint64_t);
    const std::size_t words = sizeof(jb) / kWordBytes;
    const std::size_t copy_words = words < kMaxSnapshotRegs ? words : kMaxSnapshotRegs;
    std::memcpy(snap.regs, jb, copy_words * kWordBytes);
    snap.reg_count = copy_words;
    snap.valid = true;
}

#elif defined(_WIN32)

using NtGetNextThreadFn = LONG (NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);

NtGetNextThreadFn get_nt_get_next_thread() noexcept {
    static NtGetNextThreadFn s_fn = []() noexcept -> NtGetNextThreadFn {
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        if (ntdll == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<NtGetNextThreadFn>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "NtGetNextThread")));
    }();
    return s_fn;
}

bool query_win32_stack_hi(std::uintptr_t sp, std::uintptr_t& out_hi) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(sp), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return false;
    }
    PVOID alloc_base = mbi.AllocationBase;
    std::uintptr_t hi =
        reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + static_cast<std::uintptr_t>(mbi.RegionSize);
    for (int guard = 0; guard < 64; ++guard) {
        MEMORY_BASIC_INFORMATION next{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(hi), &next, sizeof(next)) == 0) {
            break;
        }
        if (next.AllocationBase != alloc_base || next.State != MEM_COMMIT ||
            (next.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            break;
        }
        hi = reinterpret_cast<std::uintptr_t>(next.BaseAddress) +
             static_cast<std::uintptr_t>(next.RegionSize);
    }
    out_hi = hi;
    return hi > sp;
}

[[gnu::noinline]] void capture_self_snapshot_win32(ThreadSnapshot& snap,
                                                   std::uintptr_t self_sp_floor) noexcept {
    volatile std::uintptr_t floor_copy = self_sp_floor;
    std::jmp_buf jb;
    if (setjmp(jb) != 0) {
        return;
    }
    asm volatile("" : : "r"(&jb) : "memory");

    const std::uintptr_t saved_floor = floor_copy;
    snap.sp = (saved_floor != 0) ? saved_floor : reinterpret_cast<std::uintptr_t>(&jb);
    snap.is_self = true;

    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    if (tib != nullptr) {
        snap.stack_hi = reinterpret_cast<std::uintptr_t>(tib->StackBase);
        snap.stack_lo = snap.sp;
    }

    constexpr std::size_t kWordBytes = sizeof(std::uint64_t);
    const std::size_t words = sizeof(jb) / kWordBytes;
    const std::size_t copy_words = words < kMaxSnapshotRegs ? words : kMaxSnapshotRegs;
    std::memcpy(snap.regs, jb, copy_words * kWordBytes);
    snap.reg_count = copy_words;
    snap.valid = (snap.stack_hi > snap.stack_lo);
}

#endif

#if defined(__APPLE__) || defined(__linux__)
bool str_starts_with(const char* s, const char* prefix) noexcept {
    if (s == nullptr || prefix == nullptr) {
        return false;
    }
    const std::size_t n = std::strlen(prefix);
    return std::strncmp(s, prefix, n) == 0;
}

bool str_contains(const char* s, const char* needle) noexcept {
    if (s == nullptr || needle == nullptr) {
        return false;
    }
    return std::strstr(s, needle) != nullptr;
}
#endif

#if defined(__APPLE__)
bool is_ignored_macos_dso(const char* path) noexcept {
    if (path == nullptr || path[0] == '\0') {
        return true;
    }
    return str_starts_with(path, "/System/") ||
           str_starts_with(path, "/usr/lib/") ||
           str_starts_with(path, "/Library/Developer/") ||
           str_starts_with(path, "/opt/homebrew/") ||
           str_starts_with(path, "/Applications/") ||
           str_contains(path, "libasan") ||
           str_contains(path, "libubsan") ||
           str_contains(path, "liblsan") ||
           str_contains(path, "libtsan") ||
           str_contains(path, "libstdc++") ||
           str_contains(path, "libgcc");
}

void add_macos_header_ranges(const struct mach_header_64* header,
                             MemoryRange* out,
                             std::size_t max_ranges,
                             std::size_t& count) noexcept {
    if (header == nullptr) {
        return;
    }
    add_section(header, "__DATA", "__data", out, max_ranges, count);
    add_section(header, "__DATA", "__bss", out, max_ranges, count);
    add_section(header, "__DATA", "__common", out, max_ranges, count);
    add_section(header, "__DATA_DIRTY", "__data", out, max_ranges, count);
    add_section(header, "__DATA_DIRTY", "__bss", out, max_ranges, count);
}
#endif

#if defined(__linux__)
bool is_ignored_linux_dso(const char* path) noexcept {
    if (path == nullptr || path[0] == '\0') {
        return false;
    }
    return str_contains(path, "linux-vdso") ||
           str_starts_with(path, "/lib/") ||
           str_starts_with(path, "/usr/lib/") ||
           str_starts_with(path, "/usr/local/lib/") ||
           str_contains(path, "libc.so") ||
           str_contains(path, "libm.so") ||
           str_contains(path, "libpthread") ||
           str_contains(path, "libdl.so") ||
           str_contains(path, "librt.so") ||
           str_contains(path, "ld-linux") ||
           str_contains(path, "libstdc++") ||
           str_contains(path, "libgcc_s") ||
           str_contains(path, "libasan") ||
           str_contains(path, "libubsan") ||
           str_contains(path, "liblsan") ||
           str_contains(path, "libtsan") ||
           str_contains(path, "vgpreload");
}

bool phdr_contains_addr(const struct dl_phdr_info* info, std::uintptr_t addr) noexcept {
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD && ph.p_memsz > 0) {
            const auto start = static_cast<std::uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            const auto end = start + static_cast<std::uintptr_t>(ph.p_memsz);
            if (addr >= start && addr < end) {
                return true;
            }
        }
    }
    return false;
}

void add_linux_writable_segments(const struct dl_phdr_info* info,
                                 MemoryRange* out,
                                 std::size_t max_ranges,
                                 std::size_t& count) noexcept {
    for (ElfW(Half) i = 0; i < info->dlpi_phnum && count < max_ranges; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_W) != 0 && ph.p_memsz > 0) {
            const auto start = static_cast<std::uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            const auto end = start + static_cast<std::uintptr_t>(ph.p_memsz);
            out[count++] = MemoryRange{start, end};
        }
    }
}

struct PhdrCallbackCtx {
    MemoryRange* out;
    std::size_t max_ranges;
    std::size_t count;
    std::uintptr_t target_addr;
    std::uintptr_t self_addr;
};

int linux_phdr_callback(struct dl_phdr_info* info, std::size_t, void* raw_ctx) noexcept {
    auto* ctx = static_cast<PhdrCallbackCtx*>(raw_ctx);
    const bool is_main = (info->dlpi_name == nullptr || info->dlpi_name[0] == '\0');
    if (is_main) {
        add_linux_writable_segments(info, ctx->out, ctx->max_ranges, ctx->count);
        return ctx->count >= ctx->max_ranges ? 1 : 0;
    }
    if (ctx->self_addr != 0 && phdr_contains_addr(info, ctx->self_addr)) {
        return 0;
    }
    if (is_ignored_linux_dso(info->dlpi_name)) {
        return 0;
    }
    add_linux_writable_segments(info, ctx->out, ctx->max_ranges, ctx->count);
    return ctx->count >= ctx->max_ranges ? 1 : 0;
}

int linux_module_phdr_callback(struct dl_phdr_info* info, std::size_t, void* raw_ctx) noexcept {
    auto* ctx = static_cast<PhdrCallbackCtx*>(raw_ctx);
    if (!phdr_contains_addr(info, ctx->target_addr)) {
        return 0;
    }
    add_linux_writable_segments(info, ctx->out, ctx->max_ranges, ctx->count);
    return 1;
}
#endif

#if defined(_WIN32)
bool ascii_eq_ci(char a, char b) noexcept {
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    return a == b;
}

bool str_contains_ci(const char* haystack, const char* needle) noexcept {
    if (haystack == nullptr || needle == nullptr) {
        return false;
    }
    const std::size_t nlen = std::strlen(needle);
    if (nlen == 0) {
        return true;
    }
    for (std::size_t i = 0; haystack[i] != '\0'; ++i) {
        std::size_t j = 0;
        while (j < nlen && haystack[i + j] != '\0' && ascii_eq_ci(haystack[i + j], needle[j])) {
            ++j;
        }
        if (j == nlen) {
            return true;
        }
    }
    return false;
}

bool is_ignored_win_module(const char* path, const char* name) noexcept {
    if (str_contains_ci(path, "\\windows\\") ||
        str_contains_ci(path, "/windows/") ||
        str_contains_ci(path, "\\system32\\") ||
        str_contains_ci(path, "\\syswow64\\")) {
        return true;
    }
    static constexpr const char* kSysDlls[] = {
        "ntdll", "kernel32", "kernelbase", "ucrtbase", "msvcrt",
        "advapi32", "user32", "gdi32", "sechost", "rpcrt4",
        "win32u", "bcrypt", "crypt32", "ws2_32",
    };
    for (const char* s : kSysDlls) {
        if (str_contains_ci(name, s)) {
            return true;
        }
    }
    return false;
}

void add_pe_writable_sections(HMODULE mod,
                              MemoryRange* out,
                              std::size_t max_ranges,
                              std::size_t& count) noexcept {
    if (mod == nullptr || count >= max_ranges) {
        return;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return;
    }
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && count < max_ranges; ++i) {
        if ((sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) != 0 && sec[i].Misc.VirtualSize > 0) {
            const std::uintptr_t start = base + sec[i].VirtualAddress;
            const std::uintptr_t end = start + sec[i].Misc.VirtualSize;
            out[count++] = MemoryRange{start, end};
        }
    }
}
#endif

}  // namespace

void prepare_and_suspend(SnapshotSession& session,
                         std::uintptr_t self_sp_floor) noexcept {
    session.count = 0;

#if defined(__APPLE__)
    session.self_port = mach_thread_self();
    session.threads = nullptr;
    session.thread_count = 0;

    const kern_return_t kr = task_threads(
        mach_task_self(), &session.threads, &session.thread_count);
    if (kr != KERN_SUCCESS || session.threads == nullptr) {
        if (session.self_port != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), session.self_port);
            session.self_port = MACH_PORT_NULL;
        }
        return;
    }

    const std::size_t limit =
        session.thread_count < kMaxSnapshotThreads ? session.thread_count : kMaxSnapshotThreads;

    // Resolve libpthread stack metadata BEFORE suspending any peer thread so we
    // never deadlock on internal libpthread locks held by a suspended thread.
    for (std::size_t i = 0; i < limit; ++i) {
        session.suspended[i] = false;
        session.cached_has_stack[i] = false;
        session.cached_stack_lo[i] = 0;
        session.cached_stack_hi[i] = 0;

        if (session.threads[i] == session.self_port) {
            continue;
        }

        pthread_t pt = pthread_from_mach_thread_np(session.threads[i]);
        if (pt != nullptr) {
            void* hi = pthread_get_stackaddr_np(pt);
            const std::size_t sz = pthread_get_stacksize_np(pt);
            if (hi != nullptr && sz > 0) {
                const auto hi_addr = reinterpret_cast<std::uintptr_t>(hi);
                session.cached_stack_hi[i] = hi_addr;
                session.cached_stack_lo[i] = hi_addr >= sz ? hi_addr - sz : 0;
                session.cached_has_stack[i] = (session.cached_stack_hi[i] > session.cached_stack_lo[i]);
            }
        }
    }

    // Enter stop-the-world window using only lock-free Mach kernel traps.
    for (std::size_t i = 0; i < limit; ++i) {
        if (session.threads[i] == session.self_port) {
            continue;
        }
        if (thread_suspend(session.threads[i]) == KERN_SUCCESS) {
            session.suspended[i] = true;
        }
    }

    // Capture register states and stack pointers for suspended peer threads.
    for (std::size_t i = 0; i < limit; ++i) {
        if (!session.suspended[i] || session.count >= kMaxSnapshotThreads) {
            continue;
        }

        ThreadSnapshot& snap = session.snapshots[session.count];
        snap = ThreadSnapshot{};

#if defined(__aarch64__)
        arm_thread_state64_t state{};
        mach_msg_type_number_t state_count = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(session.threads[i], ARM_THREAD_STATE64,
                             reinterpret_cast<thread_state_t>(&state),
                             &state_count) == KERN_SUCCESS) {
            snap.sp = static_cast<std::uintptr_t>(arm_thread_state64_get_sp(state));
            for (std::size_t r = 0; r < 29; ++r) {
                snap.regs[r] = state.__x[r];
            }
            snap.regs[29] = static_cast<std::uint64_t>(arm_thread_state64_get_fp(state));
            snap.regs[30] = static_cast<std::uint64_t>(arm_thread_state64_get_lr(state));
            snap.reg_count = 31;
        }
#elif defined(__x86_64__)
        x86_thread_state64_t state{};
        mach_msg_type_number_t state_count = x86_THREAD_STATE64_COUNT;
        if (thread_get_state(session.threads[i], x86_THREAD_STATE64,
                             reinterpret_cast<thread_state_t>(&state),
                             &state_count) == KERN_SUCCESS) {
            snap.sp = static_cast<std::uintptr_t>(state.__rsp);
            snap.regs[0] = state.__rax;
            snap.regs[1] = state.__rbx;
            snap.regs[2] = state.__rcx;
            snap.regs[3] = state.__rdx;
            snap.regs[4] = state.__rdi;
            snap.regs[5] = state.__rsi;
            snap.regs[6] = state.__rbp;
            snap.regs[7] = state.__rsp;
            snap.regs[8] = state.__r8;
            snap.regs[9] = state.__r9;
            snap.regs[10] = state.__r10;
            snap.regs[11] = state.__r11;
            snap.regs[12] = state.__r12;
            snap.regs[13] = state.__r13;
            snap.regs[14] = state.__r14;
            snap.regs[15] = state.__r15;
            snap.reg_count = 16;
        }
#endif

        if (snap.reg_count == 0) {
            continue;
        }

        if (session.cached_has_stack[i]) {
            snap.stack_lo = session.cached_stack_lo[i];
            snap.stack_hi = session.cached_stack_hi[i];
            snap.valid = true;
        } else if (query_region_bounds(snap.sp, snap.stack_lo, snap.stack_hi)) {
            snap.valid = true;
        }

        if (snap.valid) {
            ++session.count;
        }
    }

    // Finally capture the calling thread's own registers and stack bounds.
    if (session.count < kMaxSnapshotThreads) {
        ThreadSnapshot& self_snap = session.snapshots[session.count];
        self_snap = ThreadSnapshot{};
        capture_self_snapshot(self_snap, self_sp_floor);
        if (self_snap.valid) {
            ++session.count;
        }
    }

#elif defined(__linux__)
    install_linux_signal_handler();

    const pid_t pid = getpid();
    const uid_t uid = getuid();
    session.self_tid = static_cast<pid_t>(syscall(SYS_gettid));
    session.tid_count = 0;
    session.expected_acks = 0;

    const int sig = linux_suspend_signal();
    std::size_t expected = 0;

    for (std::size_t attempt = 0; attempt < 128; ++attempt) {
        std::uint32_t epoch = g_linux_epoch_counter.fetch_add(1, std::memory_order_relaxed) + 1;
        if (epoch == 0) {
            epoch = g_linux_epoch_counter.fetch_add(1, std::memory_order_relaxed) + 1;
        }

        session.tid_count = 0;
        session.expected_acks = 0;
        g_linux_slot.store(0, std::memory_order_relaxed);
        g_linux_acked.store(0, std::memory_order_relaxed);
        g_linux_session.store(&session, std::memory_order_release);
        g_linux_active_epoch.store(epoch, std::memory_order_seq_cst);

        bool alive[kMaxSnapshotThreads]{};
        expected = 0;

        // Pass 1: enumerate and signal all existing peer threads.
        session.tid_count = enumerate_peer_tids(session.self_tid, session.tids, kMaxSnapshotThreads);
        for (std::size_t i = 0; i < session.tid_count; ++i) {
            if (send_linux_suspend_signal(pid, uid, session.tids[i], sig, epoch) == 0) {
                alive[i] = true;
                ++expected;
            }
        }
        bool ok = wait_for_acks(pid, session.tids, alive, session.tid_count, expected);

        if (ok) {
            // Pass 2: catch any thread spawned right before Pass 1 suspended its parent.
            pid_t pass2_tids[kMaxSnapshotThreads]{};
            const std::size_t pass2_count =
                enumerate_peer_tids(session.self_tid, pass2_tids, kMaxSnapshotThreads);
            const std::size_t prev_count = session.tid_count;
            for (std::size_t i = 0; i < pass2_count && session.tid_count < kMaxSnapshotThreads; ++i) {
                if (tid_already_listed(session.tids, prev_count, pass2_tids[i])) {
                    continue;
                }
                const std::size_t dst = session.tid_count++;
                session.tids[dst] = pass2_tids[i];
                if (send_linux_suspend_signal(pid, uid, pass2_tids[i], sig, epoch) == 0) {
                    alive[dst] = true;
                    ++expected;
                }
            }
            if (session.tid_count > prev_count) {
                ok = wait_for_acks(pid, session.tids, alive, session.tid_count, expected);
            }
        }

        if (ok) {
            break;
        }

        // A peer thread had SIGRTMIN+1 blocked (e.g., glibc pthread create/exit or
        // ASan registry lock) while waiting on a lock held by an already-parked thread.
        // Wake everyone, back off briefly, and retry with a fresh epoch so stale signals
        // delivered later are safely ignored.
        release_linux_threads();
        const std::size_t backoff_us =
            (attempt + 1) * 200u < 2000u ? (attempt + 1) * 200u : 2000u;
        struct timespec ts{0, static_cast<long>(backoff_us * 1000u)};
        nanosleep(&ts, nullptr);
    }

    session.expected_acks = expected;
    const std::size_t claimed = g_linux_slot.load(std::memory_order_acquire);
    session.count = claimed < kMaxSnapshotThreads ? claimed : kMaxSnapshotThreads;

    // Capture calling thread's own registers and stack floor.
    if (session.count < kMaxSnapshotThreads) {
        ThreadSnapshot& self_snap = session.snapshots[session.count];
        self_snap = ThreadSnapshot{};
        capture_self_snapshot_linux(self_snap, self_sp_floor);
        if (self_snap.valid) {
            ++session.count;
        }
    }

    // Populate [stack_lo, stack_hi) for all captured snapshots in one lock-free pass.
    resolve_all_stack_vmas(session.snapshots, session.count);
#elif defined(_WIN32)
    session.self_tid = static_cast<std::uint32_t>(GetCurrentThreadId());
    session.handle_count = 0;

    constexpr ACCESS_MASK kThreadAccess =
        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION;
    constexpr LONG kStatusNoMoreEntries = static_cast<LONG>(0x8000001A);

    // Enumerate peer threads BEFORE suspending any thread so we never deadlock on
    // kernel/loader locks. Prefer per-process NtGetNextThread (~68 us on Wine)
    // and fall back cleanly to CreateToolhelp32Snapshot (~1.3 ms) if unavailable.
    HANDLE peer_handles[kMaxSnapshotThreads]{};
    std::size_t peer_count = 0;
    bool used_nt = false;

    if (NtGetNextThreadFn nt_next = get_nt_get_next_thread(); nt_next != nullptr) {
        const HANDLE self_proc = GetCurrentProcess();
        HANDLE cursor = nullptr;
        bool cursor_saved = false;
        used_nt = true;
        for (;;) {
            HANDLE next = nullptr;
            const LONG status = nt_next(self_proc, cursor, kThreadAccess, 0, 0, &next);
            if (status < 0 || next == nullptr) {
                if (cursor == nullptr && status != kStatusNoMoreEntries) {
                    used_nt = false;
                }
                if (cursor != nullptr && !cursor_saved) {
                    CloseHandle(cursor);
                }
                break;
            }
            if (cursor != nullptr && !cursor_saved) {
                CloseHandle(cursor);
            }
            const DWORD tid = GetThreadId(next);
            if (tid != session.self_tid && peer_count < kMaxSnapshotThreads) {
                peer_handles[peer_count++] = next;
                cursor_saved = true;
            } else {
                cursor_saved = false;
            }
            cursor = next;
            if (peer_count >= kMaxSnapshotThreads) {
                if (!cursor_saved) {
                    CloseHandle(cursor);
                }
                break;
            }
        }
    }

    if (!used_nt) {
        const DWORD self_pid = GetCurrentProcessId();
        HANDLE snap_h = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap_h != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            if (Thread32First(snap_h, &te)) {
                do {
                    if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(DWORD) &&
                        te.th32OwnerProcessID == self_pid &&
                        te.th32ThreadID != session.self_tid &&
                        peer_count < kMaxSnapshotThreads) {
                        HANDLE th = OpenThread(kThreadAccess, FALSE, te.th32ThreadID);
                        if (th != nullptr) {
                            peer_handles[peer_count++] = th;
                        }
                    }
                    te.dwSize = sizeof(te);
                } while (Thread32Next(snap_h, &te));
            }
            CloseHandle(snap_h);
        }
    }

    // Suspend peers and capture integer/control registers + stack ranges.
    for (std::size_t i = 0; i < peer_count; ++i) {
        HANDLE th = peer_handles[i];
        if (session.count >= kMaxSnapshotThreads) {
            CloseHandle(th);
            continue;
        }
        const DWORD prev_suspend = SuspendThread(th);
        if (prev_suspend == static_cast<DWORD>(-1)) {
            CloseHandle(th);
            continue;
        }
        session.thread_handles[session.handle_count++] = th;

        alignas(16) CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_INTEGER | CONTEXT_CONTROL;
        if (GetThreadContext(th, &ctx)) {
            ThreadSnapshot& snap = session.snapshots[session.count];
            snap = ThreadSnapshot{};
            snap.sp = static_cast<std::uintptr_t>(ctx.Rsp);
            snap.is_self = false;
            std::size_t r = 0;
            snap.regs[r++] = ctx.Rax;
            snap.regs[r++] = ctx.Rcx;
            snap.regs[r++] = ctx.Rdx;
            snap.regs[r++] = ctx.Rbx;
            snap.regs[r++] = ctx.Rsp;
            snap.regs[r++] = ctx.Rbp;
            snap.regs[r++] = ctx.Rsi;
            snap.regs[r++] = ctx.Rdi;
            snap.regs[r++] = ctx.R8;
            snap.regs[r++] = ctx.R9;
            snap.regs[r++] = ctx.R10;
            snap.regs[r++] = ctx.R11;
            snap.regs[r++] = ctx.R12;
            snap.regs[r++] = ctx.R13;
            snap.regs[r++] = ctx.R14;
            snap.regs[r++] = ctx.R15;
            snap.regs[r++] = ctx.Rip;
            snap.reg_count = r;

            std::uintptr_t hi = 0;
            if (query_win32_stack_hi(snap.sp, hi)) {
                snap.stack_lo = snap.sp;
                snap.stack_hi = hi;
                snap.valid = true;
                ++session.count;
            }
        }
    }

    // Capture calling thread's own registers and stack floor.
    if (session.count < kMaxSnapshotThreads) {
        ThreadSnapshot& self_snap = session.snapshots[session.count];
        self_snap = ThreadSnapshot{};
        capture_self_snapshot_win32(self_snap, self_sp_floor);
        if (self_snap.valid) {
            ++session.count;
        }
    }
#else
    (void)session;
    (void)self_sp_floor;
#endif
}

void resume_and_cleanup(SnapshotSession& session) noexcept {
#if defined(__APPLE__)
    if (session.threads != nullptr) {
        const std::size_t limit =
            session.thread_count < kMaxSnapshotThreads ? session.thread_count : kMaxSnapshotThreads;
        // Resume every suspended peer first to minimize stop-the-world pause time.
        for (std::size_t i = 0; i < limit; ++i) {
            if (session.suspended[i]) {
                thread_resume(session.threads[i]);
                session.suspended[i] = false;
            }
        }
        for (mach_msg_type_number_t i = 0; i < session.thread_count; ++i) {
            mach_port_deallocate(mach_task_self(), session.threads[i]);
        }
        vm_deallocate(mach_task_self(),
                      reinterpret_cast<vm_address_t>(session.threads),
                      session.thread_count * sizeof(thread_act_t));
        session.threads = nullptr;
        session.thread_count = 0;
    }

    if (session.self_port != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), session.self_port);
        session.self_port = MACH_PORT_NULL;
    }

#elif defined(__linux__)
    release_linux_threads();
    session.expected_acks = 0;
    session.tid_count = 0;
    g_linux_session.store(nullptr, std::memory_order_release);
#elif defined(_WIN32)
    for (std::size_t i = 0; i < session.handle_count; ++i) {
        HANDLE th = static_cast<HANDLE>(session.thread_handles[i]);
        if (th != nullptr) {
            ResumeThread(th);
        }
    }
    for (std::size_t i = 0; i < session.handle_count; ++i) {
        HANDLE th = static_cast<HANDLE>(session.thread_handles[i]);
        if (th != nullptr) {
            CloseHandle(th);
            session.thread_handles[i] = nullptr;
        }
    }
    session.handle_count = 0;
#else
    (void)session;
#endif
}

std::size_t discover_module_global_ranges(const void* addr_in_module,
                                         MemoryRange* out,
                                         std::size_t max_ranges) noexcept {
    if (addr_in_module == nullptr || out == nullptr || max_ranges == 0) {
        return 0;
    }
    std::size_t count = 0;
#if defined(__APPLE__)
    Dl_info info{};
    if (dladdr(addr_in_module, &info) == 0 || info.dli_fbase == nullptr) {
        return 0;
    }
    const auto* header = static_cast<const struct mach_header_64*>(info.dli_fbase);
    add_macos_header_ranges(header, out, max_ranges, count);
#elif defined(__linux__)
    PhdrCallbackCtx ctx{out, max_ranges, 0,
                        reinterpret_cast<std::uintptr_t>(addr_in_module), 0};
    dl_iterate_phdr(&linux_module_phdr_callback, &ctx);
    count = ctx.count;
#elif defined(_WIN32)
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(addr_in_module), &mod) != 0 &&
        mod != nullptr) {
        add_pe_writable_sections(mod, out, max_ranges, count);
    }
#else
    (void)addr_in_module;
#endif
    return count;
}

std::size_t discover_global_ranges(MemoryRange* out, std::size_t max_ranges) noexcept {
    std::size_t count = 0;
#if defined(__APPLE__)
    const auto* main_header = reinterpret_cast<const struct mach_header_64*>(_dyld_get_image_header(0));
    if (main_header == nullptr) {
        return 0;
    }
    add_macos_header_ranges(main_header, out, max_ranges, count);

    Dl_info self_info{};
    const void* self_base =
        (dladdr(reinterpret_cast<const void*>(&discover_global_ranges), &self_info) != 0)
            ? self_info.dli_fbase
            : nullptr;

    const std::uint32_t img_count = _dyld_image_count();
    for (std::uint32_t i = 1; i < img_count && count < max_ranges; ++i) {
        const auto* hdr = reinterpret_cast<const struct mach_header_64*>(_dyld_get_image_header(i));
        if (hdr == nullptr || hdr == main_header ||
            (self_base != nullptr && static_cast<const void*>(hdr) == self_base)) {
            continue;
        }
        const char* name = _dyld_get_image_name(i);
        if (is_ignored_macos_dso(name)) {
            continue;
        }
        add_macos_header_ranges(hdr, out, max_ranges, count);
    }
#elif defined(__linux__)
    PhdrCallbackCtx ctx{out, max_ranges, 0, 0,
                        reinterpret_cast<std::uintptr_t>(&discover_global_ranges)};
    dl_iterate_phdr(&linux_phdr_callback, &ctx);
    count = ctx.count;
#elif defined(_WIN32)
    HMODULE main_mod = GetModuleHandleW(nullptr);
    if (main_mod == nullptr) {
        return 0;
    }
    add_pe_writable_sections(main_mod, out, max_ranges, count);

    HMODULE self_mod = nullptr;
    (void)GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCSTR>(&discover_global_ranges), &self_mod);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                           GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32 me{};
        me.dwSize = sizeof(me);
        if (Module32First(snap, &me)) {
            do {
                if (me.hModule == nullptr || me.hModule == main_mod ||
                    (self_mod != nullptr && me.hModule == self_mod)) {
                    continue;
                }
                if (is_ignored_win_module(me.szExePath, me.szModule)) {
                    continue;
                }
                add_pe_writable_sections(me.hModule, out, max_ranges, count);
            } while (count < max_ranges && Module32Next(snap, &me));
        }
        CloseHandle(snap);
    }
#else
    (void)out;
    (void)max_ranges;
#endif
    return count;
}

void register_current_thread_stack() noexcept {
#if defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) {
        return;
    }
    void* stack_addr = nullptr;
    std::size_t stack_size = 0;
    const int rc = pthread_attr_getstack(&attr, &stack_addr, &stack_size);
    (void)pthread_attr_destroy(&attr);
    if (rc != 0 || stack_addr == nullptr || stack_size == 0) {
        return;
    }

    const auto lo = reinterpret_cast<std::uintptr_t>(stack_addr);
    const auto hi = lo + stack_size;
    if (hi <= lo) {
        return;
    }

    const pid_t my_tid = static_cast<pid_t>(syscall(SYS_gettid));
    // Update existing slot if already registered.
    for (std::size_t i = 0; i < kLinuxStackCacheCap; ++i) {
        if (g_linux_stack_cache[i].tid.load(std::memory_order_acquire) == my_tid) {
            g_linux_stack_cache[i].stack_lo.store(lo, std::memory_order_relaxed);
            g_linux_stack_cache[i].stack_hi.store(hi, std::memory_order_relaxed);
            return;
        }
    }
    // Claim an empty slot with sentinel -1 before publishing my_tid.
    for (std::size_t i = 0; i < kLinuxStackCacheCap; ++i) {
        pid_t expected = 0;
        if (g_linux_stack_cache[i].tid.compare_exchange_strong(
                expected, -1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            g_linux_stack_cache[i].stack_lo.store(lo, std::memory_order_relaxed);
            g_linux_stack_cache[i].stack_hi.store(hi, std::memory_order_relaxed);
            g_linux_stack_cache[i].tid.store(my_tid, std::memory_order_release);
            return;
        }
    }
#endif
}

void unregister_current_thread_stack() noexcept {
#if defined(__linux__)
    const pid_t my_tid = static_cast<pid_t>(syscall(SYS_gettid));
    for (std::size_t i = 0; i < kLinuxStackCacheCap; ++i) {
        if (g_linux_stack_cache[i].tid.load(std::memory_order_acquire) == my_tid) {
            g_linux_stack_cache[i].tid.store(-1, std::memory_order_release);
            g_linux_stack_cache[i].stack_lo.store(0, std::memory_order_relaxed);
            g_linux_stack_cache[i].stack_hi.store(0, std::memory_order_relaxed);
            g_linux_stack_cache[i].tid.store(0, std::memory_order_release);
            return;
        }
    }
#endif
}

}  // namespace gruagach
