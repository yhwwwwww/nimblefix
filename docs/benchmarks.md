# NimbleFIX Benchmarks

**English** | [简体中文](benchmarks.zh-CN.md)

All measurements below were collected on the same machine in Release mode with real segmented mmap journal persistence (hardware SSE4.2 CRC32C, no in-memory stub store) and unified thread-safe allocation auditing (`-Wl,--wrap={malloc,calloc,realloc,aligned_alloc,posix_memalign}` plus global `operator new/delete`, including C++17 `std::align_val_t` overloads).

> Related docs: [User Guide](user-guide.md) · [Architecture](architecture.md) · [Support Matrix](session-support.md)

## Test Environment

| Item | Value |
| :--- | :--- |
| CPU | AMD Ryzen 7 7840HS (8C / 16T) |
| OS / Kernel | Linux 7.2 (`x86_64`, loopback TCP with `TCP_NODELAY`) |
| Compiler | GCC 16.2.1 (`cmake -DCMAKE_BUILD_TYPE=Release`, `-O3`) |
| Schema | Full standard **FIX 4.4** (`schemas/standard/FIX44.xml`, 912 fields, strict Header/Trailer/Body validation) |
| Persistence | Real segmented `MAP_SHARED` mmap journal + hardware SSE4.2 CRC32C (`appended` confirmation) |
| Clock | `CLOCK_MONOTONIC` (`clock_gettime`) in user space |
| Allocation Audit | Shared `bench/alloc_audit.hpp`: atomic counters wrapping `malloc`, `calloc`, `realloc`, `aligned_alloc`, `posix_memalign`, and global `operator new/delete` (covers executable and all statically linked libraries, including NimbleFIX and bundled QuickFIX; internal allocations inside dynamically linked system libraries that bypass global `operator new` are outside `--wrap` scope) |

> **Boundary Note**: Loopback TCP measurements include full Linux kernel TCP/IP stack traversal (`send`/`sendmsg` + `recv`). Pre-TCP measurements isolate pure NimbleFIX codec, schema validation, session state machine, and mmap journal cost, and Raw Non-Blocking TCP Echo baselines isolate kernel loopback cost. Both the steady-state per-message hot path and multi-segment `.ckp` checkpoint / segment-rotation maintenance perform **0** heap allocations (`0.0000 alloc/order`).

---

## 1. Burst, Open-Loop Schedule & One-Way Timestamp Benchmark (`initiator-burst-bench`)

Reproduce:
```sh
cmake --build build-cmake --target initiator-burst-bench -j
./build-cmake/initiator-burst-bench
```

### Part 0: Message Construction + FIX 4.4 Encode
*30,000 samples (5,000 warmup), alternating Market (`40=1`, no `Price`) and Limit (`40=2`, with `Price=150.25`) `NewOrderSingle`.*

| Message API | p50 | p99 | Heap Allocs |
| :--- | ---: | ---: | :---: |
| **Streaming**: `encode_fix44_stream<NewOrderSingle>` + native `if` | **121.0 ns** | **131.0 ns** | **0** |
| **Streaming**: `encode_fix44_stream<NewOrderSingle>` + `std::optional` | **121.0 ns** | **150.0 ns** | **0** |
| **Fixed**: `NewOrderSingle::Fixed<128, fix::field::...>` | **211.0 ns** | **250.0 ns** | **0** |

### Workloads 1–4: Initiator Send Mode Comparison (Loopback TCP + FIX 4.4 + mmap Journal)

Each order embeds `<t_burst_ns>-<t_send_ns>` in `ClOrdID (11)`. The receiving peer timestamps `t_recv_ns = now_ns()` immediately on `::recv()` and reports:
- **Burst->Recv (`t_recv - t_burst_start`)** *(Workloads 2 & 3)*: Intra-burst simultaneous-arrival one-way latency from batch start until the counterparty receives order `i` (batches wait for peer drain between bursts so bursts do not accumulate across batch boundaries).
- **Enq->Recv (`t_recv - t_send_stamp`)**: Per-order handoff-to-recv latency (useful for diagnosing transport queueing, though it hides head-of-line blocking when the producer blocks on I/O).
- **OpenLoop (`t_recv - t_sched`)** *(Workload 4)*: True Coordinated-Omission-Free exogenous latency driven by an independent fixed arrival schedule (`t_sched = t_origin + b * 500 µs`, **no** inter-batch drain wait), capturing both intra-burst queueing and any cross-burst backlog carry-over.

#### Workload 1: Ping-Pong (1 in-flight, 5,000 orders, 500 warmup)

| Mode | 1-Way p50 | 1-Way p99 | RTT p50 / p99 | Throughput | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **1. `DirectInitiator::send_stream()`** (1-thread, no queue) | **4.62 µs** | 7.04 µs | **8.58 µs** / 12.57 µs | 107,695 rt/s | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`** (1-thread `sendmsg`) | 4.65 µs | 7.60 µs | 8.59 µs / 13.01 µs | 111,536 rt/s | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`** (2-thread SPSC) | 5.05 µs | **6.89 µs** | **8.58 µs** / **11.25 µs** | **114,535 rt/s** | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`** (2-thread SPSC) | 5.48 µs | 8.51 µs | 9.82 µs / 14.54 µs | 96,547 rt/s | **0** |

#### Workload 2: Single-Batch Simultaneous Burst — 0 µs Strategy Compute (200 bursts × 32 orders, inter-batch drain)

| Mode | Burst->Recv p50 | Burst->Recv p99 | Enq->Recv p50 | Throughput | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **1. `DirectInitiator::send_stream()`** (1-thread, no queue) | 49.30 µs | 95.30 µs | 4.87 µs | 344,234 ord/s | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`** (1-thread `sendmsg`) | **12.56 µs** | **17.05 µs** | 9.84 µs | **1,435,952 ord/s** | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`** (2-thread SPSC + `sendmsg`) | 12.93 µs | 19.27 µs | 12.27 µs | 1,394,570 ord/s | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`** (2-thread SPSC + `sendmsg`) | 16.94 µs | 23.23 µs | 12.57 µs | 1,275,895 ord/s | **0** |

#### Workload 3: Single-Batch Simultaneous Burst + 2 µs Strategy Compute per Order (200 bursts × 32 orders, inter-batch drain)

| Mode | Burst->Recv p50 | Burst->Recv p99 | Enq->Recv p50 | Throughput | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **1. `DirectInitiator::send_stream()`** (1-thread, no queue) | 87.51 µs | 191.76 µs | 5.51 µs | 188,951 ord/s | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`** (1-thread `sendmsg`) | 78.31 µs | 83.39 µs | 42.18 µs | 361,942 ord/s | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`** (2-thread SPSC + `sendmsg`) | **41.34 µs** | **75.53 µs** | 6.49 µs | **427,094 ord/s** | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`** (2-thread SPSC + `sendmsg`) | 43.83 µs | 81.11 µs | **6.35 µs** | 398,380 ord/s | **0** |

#### Workload 4: True Open-Loop Scheduled Bursts (200 bursts × 32 orders @ 500 µs/burst = 64,000 target ord/s, NO inter-batch wait)

| Mode | OpenLoop p50 | OpenLoop p99 | OpenLoop max | Achieved Rate | Backpressure Retries | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | :---: | :---: |
| **1. `DirectInitiator::send_stream()`** (1-thread, no queue) | 49.59 µs | 96.40 µs | 113.99 µs | 64,261 ord/s | 0 | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`** (1-thread `sendmsg`) | **14.95 µs** | **18.89 µs** | **20.00 µs** | 64,303 ord/s | 0 | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`** (2-thread SPSC + `sendmsg`) | 15.86 µs | 24.11 µs | 85.69 µs | 64,302 ord/s | 0 | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`** (2-thread SPSC + `sendmsg`) | 17.67 µs | 40.04 µs | 48.84 µs | 64,302 ord/s | 0 | **0** |

---

## 2. `DirectInitiator` Layered Breakdown (`direct-initiator-bench`)

Reproduce:
```sh
cmake --build build-cmake --target direct-initiator-bench -j
./build-cmake/direct-initiator-bench 5000 30000
```

Workload: Full 912-field FIX 4.4 `NewOrderSingle` (7 scalars including `Price` + `NoPartyIDs[1]` with 3 party fields `448`/`447`/`452`, populated inside the timed loop) and 11-field `ExecutionReport`, with segmented mmap journal + SSE4.2 CRC32C.

| Boundary | p50 | p95 | p99 | Throughput | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **User Encode (`StreamWriter`)** (`encode_fix44_stream`, no session/journal) | **120.0 ns** | 130.0 ns | **150.0 ns** | **8,384,696 msgs/s** | **0** |
| **User Encode (`Fixed`)** (in-loop fill + `encode_fix44`, no session/journal) | 280.0 ns | 310.0 ns | 321.0 ns | 3,528,826 msgs/s | **0** |
| **Pre-TCP Outbound** (`DirectInitiator::send_stream` + mmap journal) | **220.0 ns** | 301.0 ns | **441.0 ns** | **4,261,906 msgs/s** | **0** |
| **Pre-TCP Inbound** (frame + parse + 912-field Schema + dual journal records + callback) | **531.0 ns** | 631.0 ns | **851.0 ns** | **1,813,728 msgs/s** | **0** |
| **Pre-TCP Combined** (total pure FIX engine round-trip budget) | **751.0 ns** | 933.0 ns | **1,242.0 ns** | **1,272,285 rt/s** | **0** |
| **Real TCP Loopback RTT** (kernel TCP + full FIX 4.4 + mmap journal + `EchoPeer`) | **9.57 µs** | 10.95 µs | **13.91 µs** | **105,393 rt/s** | **0** |
| **Raw Non-Blocking TCP Loopback Baseline** (`180B -> 200B`, `TCP_NODELAY`) | 7.68 µs | 9.93 µs | 15.83 µs | 124,968 rt/s | **0** |

---

## 3. Acceptor, `IoBackend` & Multi-Core `ShardedEngine` (`acceptor-bench`)

Reproduce (requires `-DNIMBLEFIX_ENABLE_IO_URING=ON` or `--io_uring=y` for the `io_uring` rows):
```sh
cmake -S . -B build-cmake -DCMAKE_BUILD_TYPE=Release -DNIMBLEFIX_ENABLE_IO_URING=ON \
  -DNIMBLEFIX_BUILD_STANDARD_SCHEMAS=ON -DNIMBLEFIX_BUILD_BENCHMARKS=ON
cmake --build build-cmake --target acceptor-bench -j
./build-cmake/acceptor-bench 2000 20000 8 all
./build-cmake/acceptor-bench 1000 10000 8 sharded
./build-cmake/acceptor-bench 1000 10000 16 sharded
```

### Acceptor Tiers & Single-Core `IoBackend` Comparison (`epoll` / `busy_poll` / `io_uring` + `IORING_REGISTER_FILES`)

| Tier / `IoBackend` | 1-Session p50 / p99 | 1-Session Rate (Allocs) | 8-Session p50 / p99 | 8-Session Aggregate (Allocs) |
| :--- | ---: | ---: | ---: | ---: |
| **Tier 1: Pre-TCP Acceptor** (`SessionDriver`, 912-field Schema + `send_stream` ER + mmap journal + flush) | **781 ns** / **1.01 µs** | **1,218,859 ord/s** (**0**) | — | — |
| **Tier 2/3: `epoll`** (default, sleeping) | 12.08 µs / 17.12 µs | 76,906 ord/s (**0**) | 33.13 µs / **77.52 µs** | **181,623 ord/s** (**0**) |
| **Tier 2/3: `busy_poll`** (zero-sleep spin) | **9.97 µs** / **14.32 µs** | **92,558 ord/s** (**0**) | **32.93 µs** / 80.34 µs | 180,402 ord/s (**0**) |
| **Tier 2/3: `io_uring`** (Proactor `RECV`/`SEND` + `IORING_REGISTER_FILES` / `IOSQE_FIXED_FILE`) | 11.72 µs / 17.79 µs | 78,473 ord/s (**0**) | 50.43 µs / 86.12 µs | 153,671 ord/s (**0**) |

### Multi-Core `ShardedEngine` Scaling (`acceptor-bench 1000 10000 8/16 sharded`)
*(Full 912-field `FIX44.xml` strict validation + `NoPartyIDs[1]` + `StreamWriter` `ExecutionReport` + real mmap journal, 1 shared listening port, strict 1-in-flight TCP ping-pong on 8C/16T host shared with client threads.)*

| Configuration | Sessions | p50 | p99 | p99.9 | Aggregate Throughput | Speedup vs 1-Core | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| **1-core `Engine` (`epoll`)** | 8 | 32.66 µs | 77.01 µs | 134.33 µs | 183,256 ord/s | 1.00× | **0** |
| **4-shard `ShardedEngine` (`epoll`, pinned)** | 8 | 16.44 µs | 28.39 µs | 72.69 µs | 448,974 ord/s | **2.45×** (**2.71×** lower p99) | **0** |
| **4-shard `ShardedEngine` (`epoll` + `hybrid_backoff`, pinned)** | 8 | **16.26 µs** | **21.85 µs** | **30.33 µs** | **464,869 ord/s** | **2.54×** (**3.52×** lower p99) | **0** |
| **4-shard `ShardedEngine` (`io_uring` + `hybrid_backoff`, pinned)** | 8 | 18.82 µs | 24.30 µs | 35.87 µs | 404,830 ord/s | **2.21×** (**3.17×** lower p99) | **0** |
| **1-core `Engine` (`epoll`)** | 16 | 87.32 µs | 204.76 µs | 330.57 µs | 153,667 ord/s | 1.00× | **0** |
| **4-shard `ShardedEngine` (`epoll`, pinned)** | 16 | 36.09 µs | 72.23 µs | 335.87 µs | 415,303 ord/s | **2.70×** (**2.83×** lower p99) | **0** |
| **4-shard `ShardedEngine` (`epoll` + `hybrid_backoff`, pinned)** | 16 | **33.22 µs** | 57.71 µs | 214.50 µs | **467,875 ord/s** | **3.04×** (**3.55×** lower p99) | **0** |
| **4-shard `ShardedEngine` (`io_uring` + `hybrid_backoff`, pinned)** | 16 | 35.96 µs | **56.19 µs** | **74.81 µs** | 428,078 ord/s | **2.79×** (**4.42×** lower p99.9) | **0** |

> **Selection Guide**: `epoll` is the zero-dependency default; `busy_poll` minimizes 1-session RTT on a dedicated core; `io_uring` registers active sockets via `IORING_REGISTER_FILES` (`IOSQE_FIXED_FILE`) and batches async `RECV`/`SEND` syscalls with two-phase send completion commit (`stage_tx` -> `commit_tx_written`), delivering tight `p99.9` tail latency across high session counts without spinning when idle.

---

## 4. NimbleFIX vs QuickFIX 1.16.0 — Same-Methodology Benchmark (`quickfix-parity-bench`)

Reproduce:
```sh
git submodule update --init --recursive
cmake --build build-cmake --target quickfix-parity-bench -j
./build-cmake/quickfix-parity-bench 1000 5000 schemas/standard/FIX44.xml
```

### Apples-to-Apples Controls

| Dimension | NimbleFIX | QuickFIX 1.16.0 |
| :--- | :--- | :--- |
| **Binary / Compiler** | Single benchmark binary, GCC 16.2.1 `-O3` (`-std=c++20`) | Same binary, GCC 16.2.1 `-O3` (`-std=c++17`) |
| **Clock & Allocator Hook** | `CLOCK_MONOTONIC` + unified `-Wl,--wrap={malloc,calloc,realloc,aligned_alloc,posix_memalign}` & global `operator new/delete` | Identical clock & allocator hook |
| **FIX Dictionary & Parity Gate** | Full 912-field `schemas/standard/FIX44.xml`, `ValidationLevel::strict` (Header + Trailer + Body + section order, pre-timing 12-case accept/reject equivalence gate) + `check_sending_time = true` (`120 s` skew on both `DirectInitiator` and `Engine`) | Same `schemas/standard/FIX44.xml`, `UseDataDictionary=Y`, strict validation + `CheckLatency=Y`, `MaxLatency=120` |
| **Order & Ack Payload** | `NewOrderSingle` (7 scalars + `NoPartyIDs[1]`: `448`/`447`/`452`) & 11-field `ExecutionReport` | Identical fields and repeating group |
| **Persistence** | Segmented `MAP_SHARED` mmap journal + SSE4.2 CRC32C (OS page-cache, no `fsync`) | `FIX::FileStore` (`PersistMessages=Y`, OS page-cache, no `fsync`) |
| **Logging** | Disabled | Disabled |
| **TCP Peer** | Neutral raw-TCP loopback peer (`127.0.0.1`, `TCP_NODELAY=1`) | Same peer |

### Measured Results (`1000` warmup / `5000` samples)

| Suite | NimbleFIX (p50 / p99 / alloc) | QuickFIX 1.16.0 (p50 / p99 / alloc) | Speedup (p50) |
| :--- | :--- | :--- | ---: |
| **Suite 1: Codec Encode** (`StreamWriter`) | **151 ns** / **161 ns** / **0.00** (6.22M/s) | 1,302 ns / 1,343 ns / 19.00 (765k/s) | **8.62×** |
| **Suite 1: Codec Encode** (`Fixed`) | **301 ns** / **341 ns** / **0.00** (3.27M/s) | 1,302 ns / 1,343 ns / 19.00 (765k/s) | **4.33×** |
| **Suite 2: Parse + Full `FIX44.xml` Strict + Typed Read** | **311 ns** / **331 ns** / **0.00** (3.15M/s) | 2,394 ns / 2,725 ns / 15.00 (411k/s) | **7.70×** |
| **Suite 3: TCP Initiator Ping-Pong RTT** (`DirectInitiator`) | **8.79 µs** / **13.18 µs** / **0.00** (106k rt/s) | 23.56 µs / 32.44 µs / 35.06 (42.4k rt/s) | **2.68×** |
| **Suite 3: TCP Initiator Ping-Pong RTT** (`Engine busy_poll`) | **10.30 µs** / **17.65 µs** / **0.00** (86.2k rt/s) | 23.56 µs / 32.44 µs / 35.06 (42.4k rt/s) | **2.29×** |
| **Suite 3: TCP Initiator Ping-Pong RTT** (`Engine epoll`) | **18.47 µs** / **22.95 µs** / **0.00** (54.8k rt/s) | 23.56 µs / 32.44 µs / 35.06 (42.4k rt/s) | **1.28×** |
| **Suite 4: TCP Acceptor Turnaround RTT** (`Engine busy_poll`) | **9.21 µs** / **14.78 µs** / **0.00** (92.9k ord/s) | 21.46 µs / 35.23 µs / 37.02 (42.2k ord/s) | **2.33×** |
| **Suite 4: TCP Acceptor Turnaround RTT** (`Engine epoll`) | **11.30 µs** / **20.75 µs** / **0.00** (76.1k ord/s) | 21.46 µs / 35.23 µs / 37.02 (42.2k ord/s) | **1.90×** |
| **Suite 5: Single-Batch 32-Order Burst** (`DirectInitiator::send()`, `Burst->Recv`) | **51.78 µs** / **101.74 µs** / **0.00** (323k ord/s) | 193.79 µs / 413.54 µs / 28.06 (82.6k ord/s) | **3.74×** |
| **Suite 5: Single-Batch 32-Order Burst** (`enqueue_stream` + `sendmsg`, `Burst->Recv`) | **13.62 µs** / **18.57 µs** / **0.00** (**1.64M ord/s**) | 193.79 µs / 413.54 µs / 28.06 (82.6k ord/s) | **14.18×** (**19.4×** rate) |

---

## 5. Chronicle-Grade Ceiling, Warmup, High-Concurrency & Soak Suite (`chronicle-bench`)

Reproduce:
```sh
cmake --build build-cmake --target chronicle-bench -j
./build-cmake/chronicle-bench
```

### Suite 1 & 2: Schema Pruning (`--from-fix-log`), Wire Ceiling & Raw TCP Subtraction (`20,000` samples)

| Workload | p50 | p99 | p99.9 | p99.99 | Throughput | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: |
| **Standalone Parse + Strict Validate + View** (`Full 912-Field FIX44.xml`, `csum=ON`) | **270.0 ns** | **290.0 ns** | 541.0 ns | 2.69 µs | 3,434,874 msgs/s | **0** |
| **Standalone Parse + Strict Validate + View** (`Log-Pruned FIX44`, `csum=OFF, ns`) | **260.0 ns** | **271.0 ns** | **481.0 ns** | 3.12 µs | **3,594,399 msgs/s** | **0** |
| **Pre-TCP `DirectInitiator` Round-Trip** (`Full 912-Field FIX44.xml`, `csum=ON` + mmap journal) | **641.0 ns** | **932.0 ns** | 2.84 µs | 8.69 µs | **1,510,069 rt/s** | **0** |
| **Raw Non-Blocking TCP Loopback Echo** (`180B -> 200B`, `TCP_NODELAY`) | 4.42 µs | 7.31 µs | 8.35 µs | 15.56 µs | 219,578 rt/s | **0** |
| **`DirectInitiator<fix44_pruned>` TCP Ping-Pong RTT** (`csum=OFF, ns` + mmap journal) | **5.96 µs** | **8.83 µs** | **10.23 µs** | **15.04 µs** | **163,531 rt/s** | **0** |

*Net FIX Wire + Journal + Fast EchoPeer Overhead over Raw Linux TCP Loopback: **1.54 µs p50** (~**770 ns** per side).*

### Suite 3: Cold-Cache Sparse-Arrival vs `warmup_stream` / `warmup_inbound` (`400` sparse orders, 8 MiB LLC + 256-fn L1i/BTB pollution)

| Mode | p50 | p99 | p99.9 | PMU `cache_misses` / 400 ops | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **Cold Sparse Arrival** (no warmup before signal) | 1,944 ns | 9,097 ns | 15,439 ns | 369,207 (923/op) | **0** |
| **Warmup-Protected Sparse Arrival** (`warmup_stream` + `warmup_inbound`) | **1,343–1,773 ns** | **4,027–4,799 ns** (**1.9–3.2×** faster) | **6,752–7,053 ns** (**2.2×** faster) | **213,443** (**-42.2%**) | **0** |

### Suite 4, 5 & 6: Paced 40k/s Open-Loop, 200 Concurrent Sessions, >1M msgs/s & Multi-Segment Soak

| Scenario | p50 | p99 | p99.9 | p99.99 | Sustained Rate | Heap Allocs |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: |
| **Suite 4: Paced Open-Loop `40,000 ord/s` (`80k wire msgs/s`)** (`DirectInitiator`, CO-Free `t_sched -> recv`) | **6.83 µs** | **9.92 µs** | **15.15 µs** | 36.38 µs | 40,001 ord/s | **0** |
| **Suite 5A: `200` Concurrent Active TCP Sessions** (`ShardedEngine` 4 shards, 1 port) | **20.92 µs** | **39.63 µs** | **55.57 µs** | **68.82 µs** | **360,592 ord/s** (721k wire msgs/s) | **0** |
| **Suite 5B: Multi-Shard Pipelined High-Load** (`ShardedEngine` 8 shards, 16 sessions, batch=64) | **3.38 µs**/ord | **8.80 µs**/ord | 37.74 µs | 76.90 µs | **3,892,842 ord/s** (**7.79M wire msgs/s**) | **0** |
| **Suite 6A: Multi-Segment Soak — Sync `poll_maintenance()`** (`12k` rt, `64 KiB` segs, ~95 rotations) | 53.29 µs | 171.39 µs | 463.84 µs | 774.47 µs (`max 1,078 µs`) | 17,683 rt/s | **0** |
| **Suite 6B: Multi-Segment Soak — `journal_async_maintenance=true`** (`12k` rt, ~95 rotations) | **1.90–2.14 µs** | **3.59–4.08 µs** (**42×** lower) | **5.39–5.42 µs** | **10.88–12.79 µs** (`max 51.5 µs`) | **517,728 rt/s** | **0** |
