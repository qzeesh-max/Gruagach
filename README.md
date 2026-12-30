<p align="center">
  <img src="assets/logo.png" alt="Gruagach logo" width="180" />
</p>

<h1 align="center">Gruagach</h1>

<p align="center">
  A <strong>C++26 reflection-powered</strong>, <strong>fork-based</strong>, <strong>conservative-root / precise-heap</strong> garbage collector for <strong>macOS</strong>, <strong>Linux</strong> (ARM64 &amp; x86_64), and <strong>Windows</strong> (<code>x86_64-w64-mingw32</code> / Wine) built with GCC 16 (<code>-std=c++26 -freflection</code>).
</p>

## Why "Gruagach"?

In Scottish Gaelic folklore, the **Gruagach** (a cousin of the brownie) is a protective household spirit that quietly watches over a homestead, keeping watch over the livestock and tidying up behind the scenes while the household rests—much like this collector, which takes a brief snapshot, inspects your heap quietly from a background forked process (or snapshot thread on Windows), and leaves your main process to clean up only what is no longer needed.

## Design Overview

- **C++26 Reflection Layout Discovery (`include/gruagach/reflection.hpp`)**: Uses `<meta>` (`^^T`, `std::meta::nonstatic_data_members_of`, `std::meta::bases_of`, `std::meta::annotations_of_with_type`, `std::define_static_array`) to build compile-time `TypeDescriptor` tables for every managed type—including private members, inherited bases (multiple and skipping virtual bases), nested structs, fixed/multi-dimensional arrays, `std::array`, `std::atomic<T*>`, `std::pair` (flattened directly into `ptr_offsets` for card-table fast path), `std::tuple`, `std::variant`, `std::optional`, **all standard STL containers** (`std::vector`, `std::deque`, `std::list`, `std::forward_list`, `std::set`, `std::multiset`, `std::map`, `std::multimap`, `std::unordered_set`, `std::unordered_map`, `std::unordered_multimap`, `std::flat_map`, `std::flat_set`, `std::stack`, `std::queue`, `std::priority_queue`) via lightweight concept-based dispatch with compile-time leaf pruning, and `std::unique_ptr`/`std::shared_ptr` to regular-heap objects holding managed pointers (while skipping unannotated raw pointers and all plain STL types like `std::string`, `std::vector<int>`, `std::map<std::string, double>`).
- **Managed Pointer Identification & Explicit Roots (`include/gruagach/annotations.hpp`, `include/gruagach/collector.hpp`)**:
  - `GC_MANAGED`: wraps the C++26 annotation `[[= ::gruagach::detail::managed_ptr_annotation]]` to tag raw pointers, `std::atomic<T*>`, `std::pair`, `std::tuple`, `std::variant`, `std::optional`, or any STL container of raw pointers.
  - `GC_PTR(T)` (`gruagach::GcPtr<T>`): zero-overhead single-pointer wrapper with `operator<=>` and `std::hash<GcPtr<T>>` (works directly as keys/values in `std::map`, `std::set`, `std::unordered_map`, `std::unordered_set`, `std::flat_map`, etc.).
  - `gruagach::GcRoot<T>`: **O(1) lock-free growable** explicit root backed by 1,024-slot `RootChunk`s and an intrusive `TreiberStack` freelist (no fixed 1,024-root cap), with **`noexcept` move construction/assignment** via atomic single-word slot handoff—so regular-heap domain objects (`new`, `std::make_unique`, `std::make_shared`) and `std::vector<GcRoot<T>>` can hold arbitrary numbers of managed pointers safely across reallocations and concurrent collections.
- **Tagged `operator new` (`include/gruagach/new_operator.hpp`)**:
  - `new (gruagach::gc_tag<T>) T(...)` or `GC_NEW(T, ...)` registers the allocation with its compile-time reflected `TypeDescriptor`.
  - `gruagach::Collectable` non-templated mixin powered by C++23/26 explicit object parameters ("deducing `this`") provides `gc_descriptor()`, `gc_type_name()`, `gc_ptr()`, `gc_clone()`, and fluent `gc_tap()` with zero template boilerplate and without hiding global `operator new` / `operator delete` overloads.
  - Placement `operator delete` marks failed constructions `Aborted` so destructors never run for throwing constructors.
- **Lock-Free Allocator, TLABs & Queues (`include/gruagach/treiber_stack.hpp`, `include/gruagach/allocator.hpp`)**:
  - Uses a 64-bit tagged-pointer intrusive `TreiberStack` (48-bit pointer + 16-bit ABA generation counter) because 128-bit `std::atomic` is not lock-free on GCC 16 ARM64, with stack-local jittered exponential CAS backoff (`isb` on ARM64, `pause` on x86_64) invoked only on CAS failure.
  - `mmap`-backed `SlabAllocator` with **per-thread slab caches (TLABs)** using fast TLS (`pthread_key_t` on macOS to avoid `___emutls_get_address`; trivial POD `thread_local*` on Linux; `TlsAlloc`/`FlsAlloc` on Windows), **exclusive per-thread stat slots** (`DirectStatSlot`, including `total_alloc_bytes` inside the existing 64-byte cache line with zero RMW atomics on fast-path alloc/free), **16 sharded `intake_shards_`** (eliminating single-head CAS contention), a zero-overhead slow-path trigger flag (`kAllocSlowPathFlag`), **separate leaf (`noscan`) small slab pools** (`kTotalSmallClasses = 16`, skipping BFS/card-table scans and `MEM_WRITE_WATCH`), **adaptive huge-page slabs** (`256 KB -> 512 KB -> 1 MB -> 2 MB` with Linux `MADV_HUGEPAGE` on `>= 2 MB`), central batch-transfer `TreiberStack` lists (`batch_next`), automatic flush on thread exit and `process_deletes()`, and safe allocator-slot rebinding across multiple instances.
- **Shared-Object & Multi-TU Support (`include/gruagach/export.hpp`, `gruagach_shared`)**:
  - Builds both static (`gruagach`) and shared (`gruagach_shared`: `.dylib` / `.so` / `.dll`) libraries with explicit `GRUAGACH_API` symbol exports and a single exported `g_card_table` (preventing cross-DLL/DSO card-table splitting).
  - Automatic global root discovery scans the main executable plus loaded user DSOs (skipping system/toolchain/sanitizer libraries and Gruagach itself), with explicit runtime plugin lifecycle APIs: `register_module_globals()`, `unregister_module_globals()` (call before `dlclose`/`FreeLibrary`), and `refresh_global_ranges()`.
  - Runnable examples: [examples/multi_tu/](examples/multi_tu/) (`gruagach_example_multi_tu`) and [examples/shared_plugin/](examples/shared_plugin/) (`gruagach_example_shared_plugin` loading `gruagach_sample_plugin` via `dlopen`/`LoadLibraryA`).
- **Quick Thread Snapshots & Forked Tracing (`include/gruagach/thread_snapshot.hpp`, `src/collector.cpp`)**:
  - **macOS**: resolves `libpthread` stack bounds *before* calling `thread_suspend`, snapshots thread register states via `thread_get_state` (and `setjmp` for the calling thread with `self_sp_floor` above `run_child_collector`), detaches all 16 `intake_shards_`, calls Darwin `__fork()` directly (bypassing `libSystem_atfork_prepare` / `_malloc_fork_prepare` deadlocks with `thread_suspend`), and immediately calls `thread_resume()`. Tail pages of leaf blocks `>= 64 KB` are marked `VM_INHERIT_NONE` to skip CoW copying.
  - **Linux**: installs an async-signal-safe `SIGRTMIN + 1` handler that records `ucontext_t` registers and parks peer threads on a private futex using an **epoch-guarded Dekker protocol** (`SYS_rt_tgsigqueueinfo`) with bounded 5 ms abort-and-retry (preventing deadlocks when a peer exits or creates threads with signals blocked), enumerates TIDs lock-free via `SYS_getdents64` on `/proc/self/task` (two-pass to catch mid-spawn threads), uses a **lock-free 512-slot `LinuxStackCacheSlot` registry** (`pthread_getattr_np` + `pthread_attr_getstack`) so `resolve_all_stack_vmas()` skips `/proc/self/maps` on cache hit, discovers writable `PT_LOAD` segments via `dl_iterate_phdr`, marks tail pages of leaf blocks `>= 64 KB` with `MADV_DONTFORK`, forks using raw `SYS_clone` (bypassing glibc `pthread_atfork`/`malloc` locks), and immediately wakes all peers via `FUTEX_WAKE_PRIVATE`.
  - **Windows (`x86_64-w64-mingw32`)**: uses `VirtualAlloc`/`VirtualFree`, `TlsAlloc`/`TlsGetValue` + `FlsAlloc` thread-exit cleanup, dynamically resolved **`NtGetNextThread`** from `ntdll.dll` (19.4× faster than `CreateToolhelp32Snapshot`, with fallback) + `SuspendThread` + `GetThreadContext`, PE writable-section global discovery, and **`MEM_WRITE_WATCH` two-pause concurrent marking** (`GetWriteWatch`/`ResetWriteWatch`, adaptive `win_prev_roots_cap_`/`win_prev_dyn_edges_cap_`, unwatched leaf small slabs, and async `reaper_thread_`).
  - The forked child performs strictly async-signal-safe, malloc-free tracing (single `mmap` scratch buffer + **BiBOP `O(1)` 256 KB-granule lookup + 1-bit mark bitmaps** + conservative root scan + precise reflection-driven heap graph trace) and streams unreachable `AllocHeader*` pointers over a pipe back to the parent.
  - The main process drains `pending_deletes_`, executes destructors on the main process, returns memory to the slab allocator, and flushes its TLAB back to central batch lists.
- **BiBOP `O(1)` Lookup & Generational Minor GC (`include/gruagach/annotations.hpp`, `src/collector.cpp`)**:
  - **256 KB folded card table** (`g_card_table[1 << 18]`, 512 B cards) updated via conditional write barrier inside `GcPtr<T>` constructors and assignment operators (guarded by `if !consteval`; preserves `constexpr`, `sizeof(GcPtr<T>) == sizeof(T*)`, and `std::is_standard_layout_v`), paired with compile-time `TypeDescriptor::is_leaf` and `TypeDescriptor::has_unbarriered_ptrs` flags.
  - Young/Old split intrusive lists (`young_track_head_` / `young_track_tail_` / `old_track_head_` reusing `track_next`/`track_prev`), `O(1)` promotion, `large_objs_` & `unbarriered_objs_` registries, dirty card-table remembered-set scanning, and dead-only Tarjan SCC.
  - APIs: `collect_minor()`, `collect_minor_async()`, `CollectorConfig::enable_generational_minor_gc` (default `false`), `CollectorConfig::minor_cycles_per_major` (default `4`), `CollectionStats::is_minor_gc`, `dontfork_bytes()`, and `slab_chunk_count()`.
- **Automatic GC Triggering & OS Memory-Pressure Monitoring (`include/gruagach/memory_pressure.hpp`, `src/memory_pressure.cpp`, `CollectorConfig`)**:
  - Off-fast-path triggering checks `maybe_auto_trigger()` only when `SlabAllocator::kAllocSlowPathFlag` fires (TLAB refill or `> 16 KB` allocation) and **before** pushing `hdr` onto `intake_shards_`, so half-constructed objects are never visible to the tracer.
  - Configurable classic GC tuning knobs (default remains manual `AutoCollectMode::Disabled`): `auto_mode` (`Disabled`/`Async`/`Sync`, with legacy `auto_collect_threshold_bytes > 0` enabling `Async`), `auto_delete_policy` (`Explicit`/`OnTrigger`/`BoundedOnTrigger` + `process_deletes_bounded()`), Go `GOGC`-style `heap_growth_percent` (`100%`), `min_heap_bytes` (`4 MB`), `soft_memory_limit_bytes` + `soft_limit_trigger_percent` (IHOP `85%`), `alloc_trigger_bytes`, `min_gc_interval_ms` (`10 ms`, bypassed by `Critical` pressure, soft limits, and `>= 2×` runaway bursts with a 1–2 ms floor), `max_gc_interval_ms` periodic watcher (also catches sub-batch TLAB allocations), and `oom_collect_retry` (`true`).
  - Zero-heap-allocation OS memory-pressure probes via a lazily started background watcher thread (`enable_os_memory_pressure`, `pressure_growth_divisor`, `query_memory_pressure()`, `simulate_memory_pressure()`): **macOS** (`sysctlbyname` `hw.memsize` / `kern.memorystatus_vm_pressure_level`, `host_statistics64`, `task_info(TASK_VM_INFO)`), **Linux** (`/proc/meminfo`, container-aware **cgroup v2/v1**, **PSI** `memory.pressure`, `/proc/self/statm`), and **Windows** (`GlobalMemoryStatusEx`, `K32GetProcessMemoryInfo`/`psapi.dll`, `CreateMemoryResourceNotification`).
- **Off-Thread Topological & Two-Phase Destruction (`CollectorConfig::ordered_destruction = true`)**:
  - Uses C++26 `TypeDescriptor` metadata to build a CSR dead-to-dead graph (resolving multiple-inheritance interior pointers via binary search), condenses cycles with iterative Tarjan SCC (`O(N + E)`, zero recursion), orders referrers strictly before dependees, breaks cycles deterministically by youngest `birth_cycle` descending, skips graph construction on leaf-only batches, and runs strict **two-phase reclamation** (Phase 1: all `~T()`; Phase 2: all `allocator_.deallocate(hdr)` / OS unmaps) with a `noexcept` OOM fallback.
  - **Off-thread preordering & cycle-atomic bounded deletes**: POSIX child runs malloc-free `mmap`-backed iterative Tarjan SCC (`GCTRACE2`, encoding `kFlagPreordered` / `kFlagCycleContinue` via `kWireCycleContinueBit = 1u` on `alignas(16)` `AllocHeader*`); Windows matches off-thread with `push_dead_list_ordered_win()`. `process_deletes_bounded()` preserves LIFO topological order with tail-append and keeps cycle SCCs atomic across bounded chunks.
- **Non-Blocking JVM-Style GC Logging (`include/gruagach/gc_log.hpp`, `src/gc_log.cpp`)**:
  - `AsyncGcLogger` uses a lock-free bounded **256-slot Vyukov ring buffer** drained by a lazily started background formatting/I/O thread (zero memory/threads when `Off`; drop-on-full with `[warn ][gc]` notice).
  - Zero-bloat generational metadata (`uint16_t reserved_flags`, `uint32_t birth_cycle`) fits inside existing `AllocHeader` padding (`static_assert(sizeof(AllocHeader) == 96)`), tracking `Eden` / `Survivor` / `Old`, promotions, a 16-bucket age histogram, and HotSpot-style `GcTriggerCause` labels via `GRUAGACH_GC_LOG` (`off`/`info`/`debug`/`trace`/`gc+age=trace`), `gruagach_demo --gc-log=trace`, `flush_logs()`, and `dropped_log_count()`.
- **Full Heap Drain on Exit (`drain_all()` / `drain_on_exit = true`)**:
  - `~Collector()` runs a re-entrant-safe fixed-point drain across `pending_deletes_`, `intake_shards_`, and `track_head_` without forking, invoking `~T()` on remaining `Active` objects while skipping `Aborted` constructions, followed by `TlabProcessExitGuard` releasing the main thread's TLAB.

## Allocation Lifecycle

```mermaid
flowchart TD
    subgraph Mutator["1. Allocation & Construction (Mutator Thread)"]
        A["GC_NEW(T, ...) / new (gc_tag for T)"] --> B["Resolve compile-time TypeDescriptor for T"]
        B --> C{"Block size class"}
        C -->|"Small (≤ 16 KB)"| D["Pop slot from TLAB (fallback: central batch TreiberStack / 256 KB slab)"]
        C -->|"Large (> 16 KB)"| E["Direct OS mapping (mmap / VirtualAlloc)"]
        D --> F["If kAllocSlowPathFlag: maybe_auto_trigger() before publish"]
        E --> F
        F --> G["Init AllocHeader (state = Active) & push to intake_shards_"]
        G --> H{"Construct T"}
        H -->|"Success"| I["Live managed object on heap"]
        H -->|"Throws"| J["Placement operator delete sets state = Aborted"]
    end

    subgraph STW["2. Brief Stop-the-World Snapshot & Fork"]
        K["Manual / Auto Trigger / OS Pressure / Periodic Watcher"] --> L["Suspend peers & snapshot stacks/registers (Mach / SIGRTMIN+1 / Win32)"]
        L --> M["Drain intake_shards_ into splice_adopted_locked()"]
        M -->|"state == Aborted"| N["Skip ~T() & deallocate directly"]
        M -->|"state == Active"| O["Splice into tracked list (track_head_)"]
        O --> P["Isolate snapshot (Darwin __fork() / raw SYS_clone / VirtualAlloc)"]
        P --> Q["Resume mutator threads immediately"]
    end

    subgraph Child["3. Concurrent Tracing (Forked Child / Snapshot Tracer)"]
        R["Single OS scratch buffer & iterative heapsort"] --> S["Conservative root scan (stacks, registers, globals, GcRoot)"]
        S --> T["Precise reflection BFS (GC_MANAGED, GC_PTR, vector, optional, atomic)"]
        T --> U{"Reachable?"}
        U -->|"Yes"| V["Keep state = Active"]
        U -->|"No"| W["Stream AllocHeader* batches over pipe (or queue) & _exit(0)"]
    end

    subgraph Reclaim["4. Main-Process Two-Phase Destruction & Reclamation"]
        X["Parent CAS Active -> PendingDelete"] --> Y["Push onto pending_deletes_ TreiberStack"]
        Y --> Z["process_deletes() unlinks batch under track_mutex_ & releases lock"]
        Z --> AA["Phase 1: Iterative Tarjan SCC order & run all ~T() (re-entrant safe)"]
        AA --> AB["Phase 2: allocator_.deallocate(hdr) for entire batch (TLAB push / OS unmap)"]
        AB --> AC["flush_thread_cache() back to central batch TreiberStack"]
    end

    I -.->|"Tracked until next cycle"| K
    J -.->|"Reclaimed on drain"| M
    P -->|"Copy-on-write / copied snapshot"| R
    W --> X
    N --> AB
    V -.->|"Survives to next cycle"| K
```

## Build & Test (Native)

```bash
# Direct CMake (19 unit & stress test suites + 3 examples + benchmark)
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=/opt/homebrew/bin/g++-16
cmake --build build
ctest --test-dir build --output-on-failure -V
./build/gruagach_demo --gc-log=trace

# Or via helper script (Debug & Release)
./scripts/build-and-test.sh
```

## Build & Test on Linux (Docker)

The multi-stage [Dockerfile](Dockerfile) uses the official `gcc:16` image (Debian Trixie) with CMake, Ninja, and Python 3:

- `toolchain`: base build/test/coverage/benchmark container used by `scripts/docker-*.sh`.
- `gruagach-linux`: standalone image with Debug and Release builds precompiled inside `/opt/gruagach/`.

```bash
# Build and run Debug + Release tests and demo on Linux using your working tree
./scripts/docker-test.sh

# Pass options through to build-and-test.sh (e.g., Release only)
./scripts/docker-test.sh --mode release

# Build the standalone gruagach-linux image and run it
./scripts/docker-build.sh
docker run --rm gruagach-linux

# Open an interactive shell inside the GCC 16 Linux container
./scripts/docker-shell.sh
```

## Build & Test on Windows (MinGW-w64 + Wine under Colima)

[Dockerfile.windows](Dockerfile.windows) cross-compiles with Fedora Rawhide's **GCC 16.2.1** (`x86_64-w64-mingw32-g++`, `Thread model: posix`) and runs the resulting `.exe` binaries under **Wine 11**. On Apple Silicon, enable Rosetta in Colima so Wine's preloader runs natively without `qemu-x86_64` OOM issues:

```bash
colima stop && colima start --vm-type vz --vz-rosetta --cpu 6 --memory 4

# Cross-compile and run Debug + Release tests and demo under Wine
./scripts/docker-windows-test.sh

# Windows/Wine coverage report (x86_64-w64-mingw32-gcov)
./scripts/docker-windows-coverage.sh --min-line-cov 85 --json-out benchmarks/results/coverage-windows.json

# Windows/Wine Release benchmark suite
./scripts/docker-windows-bench.sh

# Build and run the standalone gruagach-windows image
./scripts/docker-windows-build.sh
docker run --rm --platform linux/amd64 gruagach-windows
```

## Memory-Leak & Sanitizer Validation

Run all three Linux memory-safety checks inside Docker via [scripts/docker-valgrind.sh](scripts/docker-valgrind.sh):

```bash
./scripts/docker-valgrind.sh
```

- **Valgrind Memcheck** (`--leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all`): **0 bytes in 0 blocks, 0 errors** across non-forking suites, including `test_gc_exit_drain` (silent and `GRUAGACH_GC_LOG=trace`), `test_gc_pathological --drain-only`, `test_gc_stl_and_heap_roots --drain-only`, `test_gc_multi_tu --drain-only`, and `test_gc_shared_object --drain-only`.
- **AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer** (`-DGRUAGACH_ENABLE_ASAN_UBSAN=ON`): **19/19 test suites + all 3 examples passed** on Linux with 0 errors and 0 leaks.
- **Standalone LeakSanitizer** (`-DGRUAGACH_ENABLE_LSAN=ON`): **19/19 test suites + all 3 examples passed** on Linux with 0 leaks.
- **macOS `leaks --atExit` & ASan/UBSan**: **0 leaks for 0 total leaked bytes** on `test_gc_exit_drain`, `test_gc_pathological --drain-only`, `test_gc_stl_and_heap_roots --drain-only`, `test_gc_multi_tu --drain-only`, and `test_gc_shared_object --drain-only`; zero ASan/UBSan errors across all suites.

## Code Coverage

Coverage uses GCC `gcov` JSON v2 output and instruments forked child collector tracing cleanly via `__gcov_reset()` / `__gcov_dump()` under `-DGRUAGACH_COVERAGE=1` (off by default in production builds).

```bash
# macOS coverage (writes JSON summary + optional minimum gate)
./scripts/coverage.sh --min-line-cov 88 --json-out benchmarks/results/coverage-macos.json

# Linux coverage inside Docker
./scripts/docker-coverage.sh --min-line-cov 88 --json-out benchmarks/results/coverage-linux.json
```

Latest unit-test coverage baseline (9-suite milestone; full test suite now has **19 suites** adding `test_gc_drain`, `test_gc_exit_drain`, `test_gc_logging`, `test_gc_destruction_order`, `test_gc_auto_trigger`, `test_gc_generational`, `test_gc_pathological`, `test_gc_stl_and_heap_roots`, `test_gc_multi_tu`, and `test_gc_shared_object`, passing on macOS, Linux, and Windows/Wine 11):
- **macOS (`Darwin arm64`)**: **92.0%** line coverage (`1045/1136`), **72.2%** branch, **86.8%** function (`treiber_stack.hpp`: 100.0%, `allocator.cpp`: 95.8%, `new_operator.hpp`: 91.5%).
- **Linux (`Linux aarch64`)**: **92.1%** line coverage (`1153/1252`), **72.0%** branch, **87.4%** function (`treiber_stack.hpp`: 100.0%, `allocator.cpp`: 95.5%, `new_operator.hpp`: 91.5%).
- **Windows (`x86_64-w64-mingw32`, Wine 11)**: **95.6%** line coverage (`1096/1146`), **76.2%** branch, **89.0%** function (`collector.cpp`: 95.7%, `allocator.cpp`: 95.6%, `thread_snapshot.cpp`: 93.3%).

## Performance & Comparative Benchmarks

`benchmarks/bench_gc.cpp` runs **17 benchmarks** comparing Gruagach against `new`/`delete`, `std::make_unique`, `std::make_shared`, and a `std::mutex` stack—covering tight and realistic-work `TreiberStack` contention (with p99 latency and fairness), TLAB multithreaded allocation bursts, forked GC heap scaling (`1k`–`100k` live objects), sync vs async pauses, multithreaded GC scaling (`1`–`8` threads), dense cyclic reclamation (`10k` nodes), mixed-size workloads (`32B`–`32KB`), plus:

- **`[11]` Auto-GC Fast-Path Overhead**: confirms ~0 ns delta between `Manual (Disabled)`, `Auto Async (GOGC=100)`, and `Auto Async + OS Press` (macOS: `12.44 ns/op` after Stage 5; Linux: `14.74–15.17 ns/op`; Wine 11: `17.98–19.00 ns/op`).
- **`[12]` Iterative GC Parameter Sweep (200k mixed 64B/384B, ~61 MB churn)**: sweeps `heap_growth_percent` (`25%`–`400%`), `min_heap_bytes` (`512K`–`8M`), `Async` vs `Sync`, `OnTrigger` vs `BoundedOnTrigger(64/256)` vs `Explicit`, `soft_memory_limit_bytes`, `min_gc_interval_ms` (with `2×` runaway-burst override), and simulated `Warning`/`Critical` OS memory pressure. Key result: `BoundedOnTrigger(64)` achieves the best throughput + peak balance (macOS: `36.84 ms`, `2.48 MB` peak; Linux: `33.37 ms`, `3.70 MB` peak vs `61.04 MB` for `Explicit`).
- **`[13]` Multithreaded Auto-GC Churn (4T × 100k)**: exercises concurrent cyclic allocation under `Async` + `BoundedOnTrigger(256)` + live OS pressure watcher (results saved in `benchmarks/results/macos_auto_round1.json`, `macos_auto_round2.json`, and `linux_auto_round2.json`).

### Large-Heap Pause Reduction & Generational Results (Stages 1–5)

| Stage | Optimization | Benchmark / Metric | macOS (`arm64`) | Linux (`aarch64`) | Windows (Wine 11) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Stage 1** | Lock-free 512-slot Linux stack registry | `[14]` Suspend @ 4,078 VMAs | — | `194–285 µs` → **`20 µs`** | — |
| **Stage 2** | Off-thread Tarjan SCC + cycle-atomic deletes | `[15]` 20k `LinkNode` `process_deletes()` p50 | `1.323 ms` → **`0.257 ms`** (5.1×) | `1.582 ms` → **`0.305 ms`** (5.2×) | `0.380 ms` → **`0.347 ms`** |
| **Stage 3** | Leaf `MADV_DONTFORK` / `VM_INHERIT_NONE` + huge-page slabs | `[16]` 256 × 1 MB dirty leaf (STW p50 / CoW mutate) | `454` → **`117 µs`** / `1,380` → **`47 µs`** | `537` → **`198 µs`** / `318.3` → **`13.6 µs`** | — |
| **Stage 4** | `MEM_WRITE_WATCH` + `NtGetNextThread` + leaf slabs | `[4]` 100k STW / `[16b]` 200k STW / `[5]` 50k STW | — | — | `7,294` → **`193 µs`** (37.8×) / `26,650` → **`1,616 µs`** (16.5×) / `2,556` → **`657.5 µs`** |
| **Stage 4** | `NtGetNextThread` vs `CreateToolhelp32Snapshot` | `[14]` Thread enum / High-VMA suspend | — | — | `1,319` → **`68 µs`** (19.4×) / `1,610` → **`360 µs`** |
| **Stage 5** | BiBOP `O(1)` lookup + 1-bit mark bitmaps | `[4]` 100k live total | **`2,915 µs`** (34.3M obj/s) | 19.0M obj/s | `15,988` → **`2,256 µs`** (7.5×, 44.3–47.2M obj/s) |
| **Stage 5** | Generational card table & Minor GC | `[17]` 200k Old + 5k Young (Major vs Minor trace / total) | `6,654` → **`448 µs`** (14.85× / 8.12×) | `10,316` → **`537 µs`** (19.21× / 9.88×) | `6,256` → **`2,187 µs`** (2.86× / 2.61×) |

```bash
# Run Release benchmarks on both macOS and Linux (Docker) and generate comparison report
./scripts/run-benchmarks.sh
```

See the full gathered statistics and macOS (10 cores) vs Linux (6 vCPUs) comparison in [benchmarks/results/comparison-report.md](benchmarks/results/comparison-report.md).
