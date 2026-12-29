# Gruagach Performance & Coverage Comparison (macOS vs Linux)

## Executive Summary

| Metric | macOS | Linux | Highlight |
|--------|------:|------:|-----------|
| Small 64B Allocation (`gruagach_gc`) | 11.0 ns (91.2M/s) | 10.4 ns (96.4M/s) | Linux **1.56×** faster than `new` (16.2 ns); platforms within 0.6 ns |
| Async STW Pause @ 50,000 Live | 538.5 µs | 125.5 µs | **10.4×** (macOS) / **40.1×** (Linux) lower than sync `collect()` |
| Forked STW Pause @ 100,000 Live | 603.0 µs | 132.0 µs | Sub-ms on both OSes (`SYS_clone` vs Mach `fork`: 4.6× gap) |
| 4T `TreiberStack` Throughput | 316.5M/s (25.53×) | 314.0M/s (9.18×) | Outperforms `std::mutex` stack under contention on both OSes |
| Peak MT TLAB Allocation | 113.4M/s (2T) | 96.7M/s (2T) | Fast TLS + exclusive stat slots + 16 sharded `intake_shards_` |
| Cyclic 10,000-Node Reclamation | 1.56 ms (509 µs STW) | 1.15 ms (98 µs STW) | 100% reclaimed (`std::shared_ptr` leaks 100%) |
| Unit-Test Line Coverage | 92.0% (1045/1136) | 92.1% (1153/1252) | 9/9 suites passing; ≥ 90% gate met on both platforms |

### Key Takeaways

- **Allocation parity & Linux win**: With `pthread_key_t` (macOS), trivial POD `thread_local*` (Linux), exclusive per-thread stat slots, and 16 `intake_shards_`, macOS (11.0 ns) and Linux (10.4 ns) now allocate at nearly identical speed—and Linux beats `new` (16.2 ns) and `make_shared` (17.3 ns) outright.
- **Sub-millisecond async pauses**: Offloading reflection-driven tracing to a forked child cuts foreground pauses from 5.61 ms → **538.5 µs** on macOS and 5.03 ms → **125.5 µs** on Linux at 50,000 live objects (Linux's raw `SYS_clone` + futex avoids macOS Mach `fork()` overhead).
- **Lock-free advantage holds under realistic work**: Even with ~100 ns work between stack operations at 4 threads, `TreiberStack` stays **2.16×** faster on macOS (p99 500 ns vs 6000 ns) and **2.30×** faster on Linux (p99 41.5 ns vs 3187.5 ns).
- **Safe cyclic reclamation & high test coverage**: Gruagach reclaims dense 10,000-node reference cycles cleanly on the main process (2,560,000 bytes) while maintaining **92.0%** (macOS) and **92.1%** (Linux) line coverage.

## Environments

| Platform | Arch | Compiler | Build Mode | HW Threads |
|----------|------|----------|------------|------------|
| macOS | `arm64` | GCC 16.2.0 | Release | 10 |
| Linux | `arm64` | GCC 16.2.0 | Release | 6 |

## 1. Small Allocation Comparison (50,000 × 64B objects)

### 1a. Allocation Only

| Allocator | macOS Alloc (ns/op) | macOS Alloc (ops/s) | Linux Alloc (ns/op) | Linux Alloc (ops/s) | Linux/macOS Throughput |
|-----------|--------------------:|--------------------:|--------------------:|--------------------:|-----------------------:|
| `gruagach_gc` | 11.0 | 91,174,300 | 10.4 | 96,373,400 | 1.06x |
| `raw_new_delete` | 4.9 | 204,583,000 | 16.2 | 61,869,300 | 0.30x |
| `make_unique` | 4.9 | 203,417,000 | 17.1 | 58,386,400 | 0.29x |
| `make_shared` | 5.0 | 200,160,000 | 17.3 | 57,639,300 | 0.29x |

### 1b. Free / Async Collect & Combined

| Allocator | macOS Free (ns/op) | macOS STW (µs) | macOS Delete (ms) | macOS Total (ns/op) | Linux Free (ns/op) | Linux STW (µs) | Linux Delete (ms) | Linux Total (ns/op) |
|-----------|-------------------:|---------------:|------------------:|--------------------:|-------------------:|---------------:|------------------:|--------------------:|
| `gruagach_gc` | 122.3 | 403.8 | 0.70 | 133.3 | 150.2 | 174.8 | 0.85 | 160.6 |
| `raw_new_delete` | 7.8 | - | 0.39 | 12.6 | 6.4 | - | 0.32 | 22.6 |
| `make_unique` | 8.5 | - | 0.42 | 13.4 | 6.4 | - | 0.32 | 23.5 |
| `make_shared` | 9.3 | - | 0.46 | 14.3 | 7.0 | - | 0.35 | 24.3 |

## 2. Large Allocation Comparison (256 × 32 KB objects)

### 2a. Allocation Only

| Allocator | macOS Alloc (ms) | macOS Alloc (ops/s) | Linux Alloc (ms) | Linux Alloc (ops/s) | Linux/macOS Throughput |
|-----------|-----------------:|--------------------:|-----------------:|--------------------:|-----------------------:|
| `gruagach_gc_large` | 0.74 | 347,166 | 1.03 | 248,883 | 0.72x |
| `raw_new_delete_large` | 0.07 | 3,798,220 | 0.78 | 327,098 | 0.09x |

### 2b. Free / Async Collect & Combined

| Allocator | macOS Free (ms) | macOS STW (µs) | macOS Delete (ms) | macOS Total (ms) | Linux Free (ms) | Linux STW (µs) | Linux Delete (ms) | Linux Total (ms) |
|-----------|----------------:|---------------:|------------------:|-----------------:|----------------:|---------------:|------------------:|-----------------:|
| `gruagach_gc_large` | 1.30 | 511.0 | 0.28 | 2.04 | 0.75 | 99.4 | 0.38 | 1.78 |
| `raw_new_delete_large` | 0.00 | - | 0.00 | 0.07 | 0.12 | - | 0.12 | 0.90 |

## 3. Lock-Free `TreiberStack` vs `std::mutex` Stack

| Threads | macOS Treiber (ops/s) | macOS Mutex (ops/s) | macOS Speedup | Linux Treiber (ops/s) | Linux Mutex (ops/s) | Linux Speedup |
|--------:|----------------------:|--------------------:|--------------:|----------------------:|--------------------:|--------------:|
| 1 | 344,234,000 | 236,351,000 | 1.46× | 329,246,000 | 218,030,000 | 1.51× |
| 4 | 316,506,000 | 12,395,100 | 25.53× | 313,972,000 | 34,186,300 | 9.18× |

## 4. Forked GC Heap Scaling (Live Linked List)

| Live Objects | macOS STW p50 (µs) | macOS Total p50 (µs) | Linux STW p50 (µs) | Linux Total p50 (µs) | macOS/Linux STW Ratio |
|-------------:|-------------------:|---------------------:|-------------------:|---------------------:|----------------------:|
| 1,000 | 506.0 | 827.0 | 79.0 | 257.0 | 6.41x |
| 10,000 | 543.0 | 1498.0 | 71.0 | 979.0 | 7.65x |
| 50,000 | 591.0 | 5448.0 | 82.0 | 5226.0 | 7.21x |
| 100,000 | 603.0 | 14363.0 | 132.0 | 13423.0 | 4.57x |

## 5. Synchronous vs Asynchronous Forked Collection (50,000 Live Objects, 10 Cycles)

| Mode | macOS Wall (ms) | macOS Pause p50 (µs) | Linux Wall (ms) | Linux Pause p50 (µs) |
|------|----------------:|---------------------:|----------------:|---------------------:|
| Sync (`collect`) | 62.03 | 5609.0 | 58.48 | 5029.9 |
| Async (`collect_async`) | 53.38 | 538.5 | 50.54 | 125.5 |

## 6. Multithreaded GC Scaling

| Mutator Threads | macOS Alloc (ops/s) | macOS STW p50 (µs) | macOS STW max (µs) | Linux Alloc (ops/s) | Linux STW p50 (µs) | Linux STW max (µs) |
|----------------:|--------------------:|-------------------:|-------------------:|--------------------:|-------------------:|-------------------:|
| 1 | 218,270 | 481.0 | 655.0 | 111,073 | 306.0 | 399.0 |
| 2 | 435,640 | 476.0 | 569.0 | 221,516 | 297.0 | 323.0 |
| 4 | 863,069 | 523.0 | 599.0 | 445,657 | 343.0 | 358.0 |
| 8 | 1,724,430 | 540.0 | 633.0 | 913,301 | 503.0 | 950.0 |

## 7. Cyclic Graph Reclamation (10,000 Nodes × 3 `std::vector` Edges)

| Metric | macOS | Linux |
|--------|------:|------:|
| Allocation time (ms) | 0.47 | 0.45 |
| Allocation throughput (obj/s) | 21,258,500 | 22,213,700 |
| Async collect + free time (ms) | 1.56 | 1.15 |
| Async collect + free throughput (obj/s) | 6,429,210 | 8,684,600 |
| STW pause p50 (µs) | 509.0 | 98.0 |
| Main-thread delete dispatch (ms) | 0.25 | 0.23 |
| Combined alloc + free (ms) | 2.03 | 1.60 |
| Bytes reclaimed | 2,560,000 | 2,560,000 |
| `std::shared_ptr` reclamation | 0% (leaks cycle) | 0% (leaks cycle) |

## 8. `TreiberStack` vs `MutexStack` (Realistic Work ~100 ns + Fairness)

| Threads | macOS Treiber (ops/s) | macOS p99 (ns) | macOS Fair | macOS Mutex (ops/s) | macOS Speedup | Linux Treiber (ops/s) | Linux p99 (ns) | Linux Fair | Linux Mutex (ops/s) | Linux Speedup |
|--------:|----------------------:|---------------:|-----------:|--------------------:|--------------:|----------------------:|---------------:|-----------:|--------------------:|--------------:|
| 1 | 34,071,600 | 500.0 | 1.00 | 31,725,900 | 1.07× | 32,569,800 | 21.0 | 1.00 | 30,375,200 | 1.07× |
| 4 | 32,100,200 | 500.0 | 3.82 | 14,863,300 | 2.16× | 31,172,400 | 41.5 | 1.70 | 13,524,300 | 2.30× |

## 9. TLAB Multithreaded Allocation Burst (25,000 × 64B per Thread)

### 9a. Allocation Only (Barrier-Synchronized Workers)

| Threads | macOS GC (ops/s) | macOS Scale | macOS raw (ops/s) | macOS shared (ops/s) | Linux GC (ops/s) | Linux Scale | Linux raw (ops/s) | Linux shared (ops/s) |
|--------:|-----------------:|------------:|------------------:|---------------------:|-----------------:|------------:|------------------:|---------------------:|
| 1 | 91,130,000 | 1.00× | 94,697,000 | 88,235,300 | 93,492,100 | 1.00× | 53,325,600 | 50,951,300 |
| 2 | 113,379,000 | 1.24× | 118,017,000 | 120,192,000 | 96,660,200 | 1.03× | 95,425,200 | 89,583,700 |
| 4 | 101,283,000 | 1.11× | 161,900,000 | 155,925,000 | 89,396,800 | 0.96× | 113,522,000 | 110,197,000 |
| 8 | 98,457,500 | 1.08× | 207,469,000 | 164,564,000 | 90,066,700 | 0.96× | 127,402,000 | 109,341,000 |

### 9b. Free / Async Collect

| Threads | macOS GC Free (ms) | macOS STW (µs) | macOS Del (ms) | macOS raw (ms) | macOS shared (ms) | Linux GC Free (ms) | Linux STW (µs) | Linux Del (ms) | Linux raw (ms) | Linux shared (ms) |
|--------:|-------------------:|---------------:|---------------:|---------------:|------------------:|-------------------:|---------------:|---------------:|---------------:|------------------:|
| 1 | 3.31 | 662.7 | 0.27 | 0.19 | 0.22 | 2.59 | 140.0 | 0.24 | 0.16 | 0.17 |
| 2 | 8.61 | 721.0 | 0.81 | 0.20 | 0.24 | 8.99 | 197.3 | 0.81 | 0.16 | 0.17 |
| 4 | 24.55 | 1082.7 | 2.07 | 0.29 | 0.26 | 24.53 | 258.7 | 3.07 | 0.31 | 0.34 |
| 8 | 55.05 | 1542.3 | 4.68 | 0.45 | 0.50 | 52.81 | 436.3 | 6.50 | 0.77 | 0.75 |

## 10. Mixed-Size GC Workload (10,032 Objects: 32B–8KB + 32×32KB)

| Metric | macOS | Linux |
|--------|------:|------:|
| Allocation time (ms) | 1.61 | 2.77 |
| Allocation throughput (obj/s) | 6,224,870 | 3,623,000 |
| Async collect + free time (ms) | 8.20 | 6.04 |
| Async collect + free throughput (obj/s) | 1,223,950 | 1,660,970 |
| STW p50 (µs) | 1119.0 | 322.0 |
| Main-thread delete dispatch (ms) | 0.73 | 0.44 |
| Combined alloc + free (ms) | 9.81 | 8.81 |
| Bytes reclaimed | 46,116,864 | 45,723,648 |

## 11. Unit Test Code Coverage Summary

| File | macOS Line% | macOS Branch% | Linux Line% | Linux Branch% |
|------|------------:|--------------:|------------:|--------------:|
| `include/gruagach/allocator.hpp` | 100.0% | 100.0% | 100.0% | 100.0% |
| `include/gruagach/annotations.hpp` | 100.0% | 37.5% | 100.0% | 37.5% |
| `include/gruagach/collector.hpp` | 100.0% | 50.0% | 100.0% | 50.0% |
| `include/gruagach/new_operator.hpp` | 91.5% | 50.0% | 91.5% | 50.0% |
| `include/gruagach/reflection.hpp` | 97.8% | 79.2% | 97.8% | 79.2% |
| `include/gruagach/treiber_stack.hpp` | 100.0% | 80.8% | 100.0% | 83.3% |
| `src/allocator.cpp` | 95.8% | 75.9% | 95.5% | 75.7% |
| `src/collector.cpp` | 88.9% | 73.6% | 88.9% | 74.4% |
| `src/thread_snapshot.cpp` | 82.2% | 59.0% | 87.6% | 64.8% |
| **TOTAL** | **92.0%** (1045/1136) | **72.2%** | **92.1%** (1153/1252) | **72.0%** |

