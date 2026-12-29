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

- **C++26 Reflection Layout Discovery (`include/gruagach/reflection.hpp`)**: Uses `<meta>` (`^^T`, `std::meta::nonstatic_data_members_of`, `std::meta::bases_of`, `std::meta::annotations_of_with_type`, `std::define_static_array`) to build compile-time `TypeDescriptor` tables for every managed type—including private members, inherited bases (multiple and skipping virtual bases), nested structs, fixed/multi-dimensional arrays, `std::array`, `std::atomic<T*>`, `std::vector`, and `std::optional` (while skipping unannotated raw pointers).
- **Managed Pointer Identification (`include/gruagach/annotations.hpp`)**:
  - `GC_MANAGED`: wraps the C++26 annotation `[[= ::gruagach::detail::managed_ptr_annotation]]` to tag raw pointers, `std::atomic<T*>`, `std::vector<T*>`, or `std::optional<T*>` members.
  - `GC_PTR(T)` (`gruagach::GcPtr<T>`): zero-overhead single-pointer wrapper whose internal pointer is annotated with `GC_MANAGED`.
- **Tagged `operator new` (`include/gruagach/new_operator.hpp`)**:
  - `new (gruagach::gc_tag<T>) T(...)` or `GC_NEW(T, ...)` registers the allocation with its compile-time reflected `TypeDescriptor`.
  - `gruagach::Collectable` non-templated mixin powered by C++23/26 explicit object parameters ("deducing `this`") provides `gc_descriptor()`, `gc_type_name()`, `gc_ptr()`, `gc_clone()`, and fluent `gc_tap()` with zero template boilerplate and without hiding global `operator new` / `operator delete` overloads.
  - Placement `operator delete` marks failed constructions `Aborted` so destructors never run for throwing constructors.
- **Lock-Free Allocator, TLABs & Queues (`include/gruagach/treiber_stack.hpp`, `include/gruagach/allocator.hpp`)**:
  - Uses a 64-bit tagged-pointer intrusive `TreiberStack` (48-bit pointer + 16-bit ABA generation counter) because 128-bit `std::atomic` is not lock-free on GCC 16 ARM64, with stack-local jittered exponential CAS backoff (`isb` on ARM64, `pause` on x86_64) invoked only on CAS failure.
  - `mmap`-backed `SlabAllocator` with **per-thread slab caches (TLABs)** using fast TLS (`pthread_key_t` on macOS to avoid `___emutls_get_address`; trivial POD `thread_local*` on Linux), **exclusive per-thread stat slots** (zero RMW atomics on fast-path alloc/free), **16 sharded `intake_shards_`** (eliminating single-head CAS contention), central batch-transfer `TreiberStack` lists (`batch_next`), automatic flush on thread exit and `process_deletes()`, and safe allocator-slot rebinding across multiple instances.
- **Quick Thread Snapshots & Forked Tracing (`include/gruagach/thread_snapshot.hpp`, `src/collector.cpp`)**:
  - **macOS**: resolves `libpthread` stack bounds *before* calling `thread_suspend`, snapshots thread register states via `thread_get_state` (and `setjmp` for the calling thread with `self_sp_floor` above `run_child_collector`), detaches `intake_stack_`, calls `fork()`, and immediately calls `thread_resume()`.
  - **Linux**: installs an async-signal-safe `SIGRTMIN + 1` handler that records `ucontext_t` registers and parks peer threads on a private futex, enumerates TIDs lock-free via `SYS_getdents64` on `/proc/self/task` (two-pass to catch mid-spawn threads), resolves stack VMAs via `/proc/self/maps`, discovers writable `PT_LOAD` segments via `dl_iterate_phdr`, forks using raw `SYS_clone` (bypassing glibc `pthread_atfork`/`malloc` locks), and immediately wakes all peers via `FUTEX_WAKE_PRIVATE`.
  - **Windows (`x86_64-w64-mingw32`)**: uses `VirtualAlloc`/`VirtualFree`, `TlsAlloc`/`TlsGetValue` + `FlsAlloc` thread-exit cleanup, `CreateToolhelp32Snapshot` + `SuspendThread` + `GetThreadContext`, PE writable-section global discovery, and a `VirtualAlloc`-backed point-in-time snapshot tracer (with async `reaper_thread_`, since Win32/Wine lacks `fork()` and `RtlCloneUserProcess` is a stub in Wine).
  - The forked child performs strictly async-signal-safe, malloc-free tracing (single `mmap` scratch buffer + iterative heapsort + conservative root scan + precise reflection-driven heap graph trace) and streams unreachable `AllocHeader*` pointers over a pipe back to the parent.
  - The main process drains `pending_deletes_`, executes destructors on the main process, returns memory to the slab allocator, and flushes its TLAB back to central batch lists.

## Allocation Lifecycle

```mermaid
flowchart TD
    subgraph Mutator["1. Allocation & Construction (Mutator Thread)"]
        A["GC_NEW(T, ...) / new (gc_tag for T)"] --> B["Resolve compile-time TypeDescriptor for T"]
        B --> C{"Block size class"}
        C -->|"Small (≤ 16 KB)"| D["Pop slot from TLAB (fallback: central batch TreiberStack / 256 KB mmap slab)"]
        C -->|"Large (> 16 KB)"| E["Direct mmap block"]
        D --> F["Init AllocHeader (state = Active) & push to intake_stack_"]
        E --> F
        F --> G{"Construct T"}
        G -->|"Success"| H["Live managed object on heap"]
        G -->|"Throws"| I["Placement operator delete sets state = Aborted"]
    end

    subgraph STW["2. Brief Stop-the-World Snapshot & Fork"]
        J["Collector::collect() / collect_async()"] --> K["Suspend peers & snapshot stacks/registers (Mach on macOS, SIGRTMIN+1 + futex on Linux)"]
        K --> L["Drain intake_stack_ into splice_adopted_locked()"]
        L -->|"state == Aborted"| M["Skip ~T() & deallocate directly"]
        L -->|"state == Active"| N["Splice into tracked list (track_head_)"]
        N --> O["Fork child (fork on macOS / raw SYS_clone on Linux)"]
        O --> P["Resume mutator threads immediately"]
    end

    subgraph Child["3. Concurrent Tracing (Forked Child Process)"]
        Q["Single mmap scratch buffer & iterative heapsort"] --> R["Conservative root scan (stacks, registers, globals, GcRoot)"]
        R --> S["Precise reflection BFS (GC_MANAGED, GC_PTR, vector, optional, atomic)"]
        S --> T{"Reachable?"}
        T -->|"Yes"| U["Keep state = Active"]
        T -->|"No"| V["Stream AllocHeader* batches over pipe & _exit(0)"]
    end

    subgraph Reclaim["4. Main-Process Delete Dispatch & Reclamation"]
        W["Parent reads pipe & CAS Active -> PendingDelete"] --> X["Push onto pending_deletes_ TreiberStack"]
        X --> Y["process_deletes() unlinks under track_mutex_ & releases lock"]
        Y --> Z["Run ~T() on main process (re-entrant safe)"]
        Z --> AA["allocator_.deallocate(hdr) (TLAB push / large munmap)"]
        AA --> AB["flush_thread_cache() back to central batch TreiberStack"]
    end

    H -.->|"Tracked until next cycle"| J
    I -.->|"Reclaimed on drain"| L
    O -->|"Copy-on-write snapshot"| Q
    V --> W
    M --> AA
    U -.->|"Survives to next cycle"| J
```

## Build & Test (Native)

```bash
# Direct CMake (9 unit tests + demo + benchmark)
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=/opt/homebrew/bin/g++-16
cmake --build build
ctest --test-dir build --output-on-failure -V
./build/gruagach_demo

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

## Code Coverage

Coverage uses GCC `gcov` JSON v2 output and instruments forked child collector tracing cleanly via `__gcov_reset()` / `__gcov_dump()` under `-DGRUAGACH_COVERAGE=1` (off by default in production builds).

```bash
# macOS coverage (writes JSON summary + optional minimum gate)
./scripts/coverage.sh --min-line-cov 88 --json-out benchmarks/results/coverage-macos.json

# Linux coverage inside Docker
./scripts/docker-coverage.sh --min-line-cov 88 --json-out benchmarks/results/coverage-linux.json
```

Latest unit-test coverage across 9 test suites (including deducing-`this` CRTP hierarchies and adversarial stress tests):
- **macOS (`Darwin arm64`)**: **92.0%** line coverage (`1045/1136`), **72.2%** branch, **86.8%** function (`treiber_stack.hpp`: 100.0%, `allocator.cpp`: 95.8%, `new_operator.hpp`: 91.5%).
- **Linux (`Linux aarch64`)**: **92.1%** line coverage (`1153/1252`), **72.0%** branch, **87.4%** function (`treiber_stack.hpp`: 100.0%, `allocator.cpp`: 95.5%, `new_operator.hpp`: 91.5%).
- **Windows (`x86_64-w64-mingw32`, Wine 11)**: **95.6%** line coverage (`1096/1146`), **76.2%** branch, **89.0%** function (`collector.cpp`: 95.7%, `allocator.cpp`: 95.6%, `thread_snapshot.cpp`: 93.3%).

## Performance & Comparative Benchmarks

`benchmarks/bench_gc.cpp` runs 10 benchmarks comparing Gruagach against `new`/`delete`, `std::make_unique`, `std::make_shared`, and a `std::mutex` stack—covering tight and realistic-work `TreiberStack` contention (with p99 latency and fairness), TLAB multithreaded allocation bursts, forked GC heap scaling (`1k`–`100k` live objects), sync vs async pauses, multithreaded GC scaling (`1`–`8` threads), dense cyclic reclamation (`10k` nodes), and mixed-size workloads (`32B`–`32KB`).

```bash
# Run Release benchmarks on both macOS and Linux (Docker) and generate comparison report
./scripts/run-benchmarks.sh
```

See the full gathered statistics and macOS (10 cores) vs Linux (6 vCPUs) comparison in [benchmarks/results/comparison-report.md](benchmarks/results/comparison-report.md).
