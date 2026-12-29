# Gruagach Performance & Coverage Comparison (macOS vs Linux)

## Environments

| Platform | Arch | Compiler | Build Mode | HW Threads |
|----------|------|----------|------------|------------|
| macOS | `arm64` | GCC 16.2.0 | Release | 10 |
| Linux | `arm64` | GCC 16.2.0 | Release | 6 |

## 1. Small Allocation Comparison (50,000 × 64B objects)

| Allocator | macOS (ns/op) | macOS (ops/s) | Linux (ns/op) | Linux (ops/s) | Linux/macOS Throughput |
|-----------|--------------:|--------------:|--------------:|--------------:|-----------------------:|
| `gc_new_and_collect` | 140.2 | 7,131,450 | 159.0 | 6,288,640 | 0.88x |
| `raw_new_delete` | 13.0 | 76,687,100 | 23.5 | 42,466,400 | 0.55x |
| `make_unique` | 12.5 | 79,694,000 | 23.6 | 42,414,700 | 0.53x |
| `make_shared` | 14.0 | 71,408,200 | 26.8 | 37,250,200 | 0.52x |

## 2. Large Allocation Comparison (256 × 32 KB objects)

| Allocator | macOS (ms) | macOS (ops/s) | Linux (ms) | Linux (ops/s) | Linux/macOS Throughput |
|-----------|-----------:|--------------:|-----------:|--------------:|-----------------------:|
| `gc_new_large_mmap` | 2.08 | 123,362 | 1.69 | 151,123 | 1.23x |
| `raw_new_delete_large` | 0.07 | 3,636,360 | 0.92 | 278,823 | 0.08x |

## 3. Lock-Free `TreiberStack` vs `std::mutex` Stack

| Threads | macOS Treiber (ops/s) | macOS Mutex (ops/s) | macOS Speedup | Linux Treiber (ops/s) | Linux Mutex (ops/s) | Linux Speedup |
|--------:|----------------------:|--------------------:|--------------:|----------------------:|--------------------:|--------------:|
| 1 | 336,927,000 | 233,973,000 | 1.44× | 335,922,000 | 220,154,000 | 1.53× |
| 4 | 261,934,000 | 81,681,000 | 3.21× | 306,862,000 | 30,090,900 | 10.20× |

## 4. Forked GC Heap Scaling (Live Linked List)

| Live Objects | macOS STW p50 (µs) | macOS Total p50 (µs) | Linux STW p50 (µs) | Linux Total p50 (µs) | macOS/Linux STW Ratio |
|-------------:|-------------------:|---------------------:|-------------------:|---------------------:|----------------------:|
| 1,000 | 515.0 | 880.0 | 72.0 | 249.0 | 7.15x |
| 10,000 | 519.0 | 1512.0 | 76.0 | 1026.0 | 6.83x |
| 50,000 | 549.0 | 5474.0 | 91.0 | 5002.0 | 6.03x |
| 100,000 | 576.0 | 16135.0 | 125.0 | 12834.0 | 4.61x |

## 5. Synchronous vs Asynchronous Forked Collection (50,000 Live Objects, 10 Cycles)

| Mode | macOS Wall (ms) | macOS Pause p50 (µs) | Linux Wall (ms) | Linux Pause p50 (µs) |
|------|----------------:|---------------------:|----------------:|---------------------:|
| Sync (`collect`) | 60.81 | 5451.0 | 58.22 | 5047.3 |
| Async (`collect_async`) | 54.01 | 517.5 | 49.42 | 114.0 |

## 6. Multithreaded GC Scaling

| Mutator Threads | macOS Alloc (ops/s) | macOS STW p50 (µs) | macOS STW max (µs) | Linux Alloc (ops/s) | Linux STW p50 (µs) | Linux STW max (µs) |
|----------------:|--------------------:|-------------------:|-------------------:|--------------------:|-------------------:|-------------------:|
| 1 | 216,978 | 520.0 | 634.0 | 110,973 | 304.0 | 373.0 |
| 2 | 431,404 | 543.0 | 563.0 | 221,414 | 313.0 | 337.0 |
| 4 | 864,323 | 495.0 | 585.0 | 445,023 | 333.0 | 375.0 |
| 8 | 1,710,560 | 526.0 | 612.0 | 909,091 | 695.0 | 1484.0 |

## 7. Cyclic Graph Reclamation (10,000 Nodes × 3 `std::vector` Edges)

| Metric | macOS | Linux |
|--------|------:|------:|
| Average cycle time (ms) | 1.59 | 1.07 |
| Throughput (obj/s) | 6,281,410 | 9,346,710 |
| Bytes reclaimed | 2,560,000 | 2,560,000 |
| `std::shared_ptr` reclamation | 0% (leaks cycle) | 0% (leaks cycle) |

## 8. `TreiberStack` vs `MutexStack` (Realistic Work ~100 ns + Fairness)

| Threads | macOS Treiber (ops/s) | macOS p99 (ns) | macOS Fair | macOS Mutex (ops/s) | macOS Speedup | Linux Treiber (ops/s) | Linux p99 (ns) | Linux Fair | Linux Mutex (ops/s) | Linux Speedup |
|--------:|----------------------:|---------------:|-----------:|--------------------:|--------------:|----------------------:|---------------:|-----------:|--------------------:|--------------:|
| 1 | 30,478,500 | 500.0 | 1.00 | 30,248,000 | 1.01× | 33,037,400 | 21.0 | 1.00 | 30,076,900 | 1.10× |
| 4 | 30,724,300 | 500.0 | 2.50 | 16,473,100 | 1.87× | 31,661,600 | 21.0 | 3.80 | 20,255,300 | 1.56× |

## 9. TLAB Multithreaded Allocation Burst (25,000 × 64B per Thread)

| Threads | macOS GC (ops/s) | macOS Scale | macOS raw (ops/s) | macOS shared (ops/s) | Linux GC (ops/s) | Linux Scale | Linux raw (ops/s) | Linux shared (ops/s) |
|--------:|-----------------:|------------:|------------------:|---------------------:|-----------------:|------------:|------------------:|---------------------:|
| 1 | 6,705,410 | 1.00× | 53,724,900 | 49,833,900 | 9,563,770 | 1.00× | 34,112,000 | 32,389,500 |
| 2 | 6,894,650 | 1.03× | 78,740,200 | 75,376,900 | 6,850,590 | 0.72× | 63,877,800 | 62,157,100 |
| 4 | 5,700,500 | 0.85× | 97,688,000 | 94,936,700 | 6,217,890 | 0.65× | 111,498,000 | 121,163,000 |
| 8 | 5,043,880 | 0.75× | 145,596,000 | 129,394,000 | 5,725,340 | 0.60× | 119,473,000 | 106,323,000 |

## 10. Mixed-Size GC Workload (10,032 Objects: 32B–8KB + 32×32KB)

| Metric | macOS | Linux |
|--------|------:|------:|
| Average cycle time (ms) | 10.02 | 8.37 |
| Throughput (obj/s) | 1,001,700 | 1,198,390 |
| STW p50 (µs) | 1099.0 | 295.0 |
| Bytes reclaimed | 46,116,864 | 45,723,648 |

## 11. Unit Test Code Coverage Summary

| File | macOS Line% | macOS Branch% | Linux Line% | Linux Branch% |
|------|------------:|--------------:|------------:|--------------:|
| `include/gruagach/allocator.hpp` | 100.0% | 100.0% | 100.0% | 100.0% |
| `include/gruagach/annotations.hpp` | 100.0% | 37.5% | 100.0% | 37.5% |
| `include/gruagach/collector.hpp` | 100.0% | 50.0% | 100.0% | 50.0% |
| `include/gruagach/new_operator.hpp` | 91.5% | 50.0% | 91.5% | 50.0% |
| `include/gruagach/reflection.hpp` | 97.8% | 79.2% | 97.8% | 79.2% |
| `include/gruagach/treiber_stack.hpp` | 97.5% | 76.9% | 100.0% | 83.3% |
| `src/allocator.cpp` | 98.5% | 86.3% | 98.5% | 86.3% |
| `src/collector.cpp` | 89.0% | 73.4% | 89.0% | 74.2% |
| `src/thread_snapshot.cpp` | 82.2% | 59.0% | 84.0% | 61.4% |
| **TOTAL** | **92.2%** (956/1037) | **73.6%** | **91.8%** (1057/1152) | **72.5%** |

