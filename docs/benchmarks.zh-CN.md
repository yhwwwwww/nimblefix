# NimbleFIX 性能基准

[English](benchmarks.md) | **简体中文**

以下全部数据均在同一台机器的 Release 模式下采集，开启真实分段 mmap 日志持久化（SSE4.2 硬件 CRC32C，无内存桩存储）并通过统一的线程安全分配审计器（`-Wl,--wrap={malloc,calloc,realloc,aligned_alloc,posix_memalign}` 与全局 `operator new/delete`，含 C++17 `std::align_val_t` 重载）审计热路径堆分配。

> 相关文档：[使用手册](user-guide.zh-CN.md) · [架构设计](architecture.zh-CN.md) · [支持边界矩阵](session-support.zh-CN.md)

## 测试环境

| 项目 | 配置 |
| :--- | :--- |
| CPU | AMD Ryzen 7 7840HS（8 核 16 线程） |
| 系统 / 内核 | Linux 7.2（`x86_64`，本机 Loopback TCP 开启 `TCP_NODELAY`） |
| 编译器 | GCC 16.2.1（`cmake -DCMAKE_BUILD_TYPE=Release`，`-O3`） |
| 字典 | 完整标准 **FIX 4.4**（`schemas/standard/FIX44.xml`，912 字段，覆盖 Header/Trailer/Body 严格校验） |
| 持久化 | 真实分段 `MAP_SHARED` mmap 日志 + SSE4.2 硬件 CRC32C（`appended` 确认级别） |
| 时钟 | 用户态 `CLOCK_MONOTONIC`（`clock_gettime`） |
| 分配审计口径 | 共享 `bench/alloc_audit.hpp`：原子计数拦截 `malloc`/`calloc`/`realloc`/`aligned_alloc`/`posix_memalign` 与全局 `operator new/delete`（覆盖可执行文件及所有静态链接库，含 NimbleFIX 与内嵌 QuickFIX；动态链接系统库内部未经过全局 `operator new` 的分配不在 `--wrap` 覆盖范围内） |

> **边界说明**：Loopback TCP 测量包含完整 Linux 内核 TCP/IP 协议栈开销（`send`/`sendmsg` + `recv`）；Pre-TCP 测量隔离纯 NimbleFIX 编解码、字典校验、会话状态机与 mmap 日志开销，同时提供非阻塞 Raw TCP Echo 基线用于剥离内核网络耗时。无论是每笔消息稳态热路径，还是长周期多段 `.ckp` 检查点写盘与日志分段轮转，全程均为严格 **0** 次堆分配（`0.0000 alloc/order`）。

---

## 1. 爆发、开放循环定时调度与单向时间戳基准（`initiator-burst-bench`）

复现命令：
```sh
cmake --build build-cmake --target initiator-burst-bench -j
./build-cmake/initiator-burst-bench
```

### Part 0：消息构造 + FIX 4.4 编码
*30,000 样本（5,000 预热），交替构造市价单（`40=1`，无 `Price`）与限价单（`40=2`，带 `Price=150.25`）`NewOrderSingle`。*

| 消息 API | p50 | p99 | 堆分配 |
| :--- | ---: | ---: | :---: |
| **流式编码**：`encode_fix44_stream<NewOrderSingle>` + 原生 `if` | **121.0 ns** | **131.0 ns** | **0** |
| **流式编码**：`encode_fix44_stream<NewOrderSingle>` + `std::optional` | **121.0 ns** | **150.0 ns** | **0** |
| **固定模板**：`NewOrderSingle::Fixed<128, fix::field::...>` | **211.0 ns** | **250.0 ns** | **0** |

### 负载 1–4：Initiator 发送模式对比（本机 TCP + FIX 4.4 + mmap 日志）

每笔订单在 `ClOrdID (11)` 中携带 `<t_burst_ns>-<t_send_ns>`，对端在 `::recv()` 后立即打时间戳 `t_recv_ns`，报告三类指标：
- **Burst->Recv（`t_recv - t_burst_start`）** *（负载 2、3）*：单批同时到达爆发场景下，从批次开始时刻至对端收到第 `i` 笔订单的单向耗时（批次间等待对端收完以隔离各批）。
- **Enq->Recv（`t_recv - t_send_stamp`）**：从入队/发起发送到对端收到的耗时（适合诊断传输队列，但在生产者被 I/O 阻塞时会掩盖队头阻塞）。
- **OpenLoop（`t_recv - t_sched`）** *（负载 4）*：由独立外部时间表（`t_sched = t_origin + b * 500 µs`，**批次间不等待排空**）驱动的真正无 Coordinated Omission 开放循环延迟，完整计入批内排队与跨批积压传导。

#### 负载 1：Ping-Pong（1 笔在途，5,000 笔，500 预热）

| 模式 | 单向 p50 | 单向 p99 | RTT p50 / p99 | 吞吐 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **1. `DirectInitiator::send_stream()`**（单线程无队列） | **4.62 µs** | 7.04 µs | **8.58 µs** / 12.57 µs | 107,695 rt/s | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`**（单线程 `sendmsg`） | 4.65 µs | 7.60 µs | 8.59 µs / 13.01 µs | 111,536 rt/s | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`**（双线程 SPSC） | 5.05 µs | **6.89 µs** | **8.58 µs** / **11.25 µs** | **114,535 rt/s** | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`**（双线程 SPSC） | 5.48 µs | 8.51 µs | 9.82 µs / 14.54 µs | 96,547 rt/s | **0** |

#### 负载 2：单批同时到达爆发 —— 0 µs 策略计算（200 批 × 32 笔，批间排空）

| 模式 | Burst->Recv p50 | Burst->Recv p99 | Enq->Recv p50 | 吞吐 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **1. `DirectInitiator::send_stream()`**（单线程无队列） | 49.30 µs | 95.30 µs | 4.87 µs | 344,234 ord/s | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`**（单线程 `sendmsg`） | **12.56 µs** | **17.05 µs** | 9.84 µs | **1,435,952 ord/s** | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`**（双线程 SPSC + `sendmsg`） | 12.93 µs | 19.27 µs | 12.27 µs | 1,394,570 ord/s | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`**（双线程 SPSC + `sendmsg`） | 16.94 µs | 23.23 µs | 12.57 µs | 1,275,895 ord/s | **0** |

#### 负载 3：单批同时到达爆发 + 每笔 2 µs 策略计算（200 批 × 32 笔，批间排空）

| 模式 | Burst->Recv p50 | Burst->Recv p99 | Enq->Recv p50 | 吞吐 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **1. `DirectInitiator::send_stream()`**（单线程无队列） | 87.51 µs | 191.76 µs | 5.51 µs | 188,951 ord/s | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`**（单线程 `sendmsg`） | 78.31 µs | 83.39 µs | 42.18 µs | 361,942 ord/s | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`**（双线程 SPSC + `sendmsg`） | **41.34 µs** | **75.53 µs** | 6.49 µs | **427,094 ord/s** | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`**（双线程 SPSC + `sendmsg`） | 43.83 µs | 81.11 µs | **6.35 µs** | 398,380 ord/s | **0** |

#### 负载 4：开放循环定时突发（200 批 × 32 笔 @ 每批 500 µs = 64,000 目标 ord/s，批间不等待）

| 模式 | OpenLoop p50 | OpenLoop p99 | OpenLoop max | 实际速率 | 背压重试 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | :---: | :---: |
| **1. `DirectInitiator::send_stream()`**（单线程无队列） | 49.59 µs | 96.40 µs | 113.99 µs | 64,261 ord/s | 0 | **0** |
| **2. `DirectInitiator::enqueue_stream()+flush()`**（单线程 `sendmsg`） | **14.95 µs** | **18.89 µs** | **20.00 µs** | 64,303 ord/s | 0 | **0** |
| **3. `DirectInitiator + DirectSendQueue::try_push_stream()`**（双线程 SPSC + `sendmsg`） | 15.86 µs | 24.11 µs | 85.69 µs | 64,302 ord/s | 0 | **0** |
| **4. `Engine(busy_poll) + ProducerLane::send_stream()`**（双线程 SPSC + `sendmsg`） | 17.67 µs | 40.04 µs | 48.84 µs | 64,302 ord/s | 0 | **0** |

---

## 2. `DirectInitiator` 分层耗时拆解（`direct-initiator-bench`）

复现命令：
```sh
cmake --build build-cmake --target direct-initiator-bench -j
./build-cmake/direct-initiator-bench 5000 30000
```

负载：全量 912 字段 FIX 4.4 `NewOrderSingle`（7 个标量含 `Price` + `NoPartyIDs[1]`，含 3 个参与方字段 `448`/`447`/`452`，循环内现场构造）与 11 字段 `ExecutionReport`，启用分段 mmap 日志 + SSE4.2 CRC32C。

| 测量边界 | p50 | p95 | p99 | 吞吐 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **纯用户编码（`StreamWriter`）**（无会话/日志） | **120.0 ns** | 130.0 ns | **150.0 ns** | **8,384,696 msgs/s** | **0** |
| **纯用户编码（`Fixed`）**（循环内填充 + 编码，无会话/日志） | 280.0 ns | 310.0 ns | 321.0 ns | 3,528,826 msgs/s | **0** |
| **Pre-TCP 出站**（`DirectInitiator::send_stream` + mmap 日志） | **220.0 ns** | 301.0 ns | **441.0 ns** | **4,261,906 msgs/s** | **0** |
| **Pre-TCP 入站**（分帧 + 解析 + 912 字段校验 + 双日志记录 + 回调） | **531.0 ns** | 631.0 ns | **851.0 ns** | **1,813,728 msgs/s** | **0** |
| **Pre-TCP 往返总计**（纯 FIX 引擎往返总预算） | **751.0 ns** | 933.0 ns | **1,242.0 ns** | **1,272,285 rt/s** | **0** |
| **真实 TCP Loopback RTT**（内核 TCP + 全量 FIX 4.4 + mmap 日志 + `EchoPeer`） | **9.57 µs** | 10.95 µs | **13.91 µs** | **105,393 rt/s** | **0** |
| **非阻塞 Raw TCP Loopback 基线**（`180B -> 200B`，`TCP_NODELAY`） | 7.68 µs | 9.93 µs | 15.83 µs | 124,968 rt/s | **0** |

---

## 3. Acceptor、`IoBackend` 与多核 `ShardedEngine`（`acceptor-bench`）

复现命令（测量 `io_uring` 需开启 `-DNIMBLEFIX_ENABLE_IO_URING=ON` 或 `--io_uring=y`）：
```sh
cmake -S . -B build-cmake -DCMAKE_BUILD_TYPE=Release -DNIMBLEFIX_ENABLE_IO_URING=ON \
  -DNIMBLEFIX_BUILD_STANDARD_SCHEMAS=ON -DNIMBLEFIX_BUILD_BENCHMARKS=ON
cmake --build build-cmake --target acceptor-bench -j
./build-cmake/acceptor-bench 2000 20000 8 all
./build-cmake/acceptor-bench 1000 10000 8 sharded
./build-cmake/acceptor-bench 1000 10000 16 sharded
```

### Acceptor 分层与单核 `IoBackend` 对比（`epoll` / `busy_poll` / `io_uring` + `IORING_REGISTER_FILES`）

| 层级 / `IoBackend` | 单会话 p50 / p99 | 单会话吞吐（堆分配） | 8 会话 p50 / p99 | 8 会话总吞吐（堆分配） |
| :--- | ---: | ---: | ---: | ---: |
| **Tier 1：Pre-TCP Acceptor**（`SessionDriver`，912 字段校验 + `send_stream` ER + mmap 日志 + flush） | **781 ns** / **1.01 µs** | **1,218,859 ord/s**（**0**） | — | — |
| **Tier 2/3：`epoll`**（默认，空闲休眠） | 12.08 µs / 17.12 µs | 76,906 ord/s（**0**） | 33.13 µs / **77.52 µs** | **181,623 ord/s**（**0**） |
| **Tier 2/3：`busy_poll`**（零休眠忙轮询） | **9.97 µs** / **14.32 µs** | **92,558 ord/s**（**0**） | **32.93 µs** / 80.34 µs | 180,402 ord/s（**0**） |
| **Tier 2/3：`io_uring`**（Proactor `RECV`/`SEND` + `IORING_REGISTER_FILES` / `IOSQE_FIXED_FILE`） | 11.72 µs / 17.79 µs | 78,473 ord/s（**0**） | 50.43 µs / 86.12 µs | 153,671 ord/s（**0**） |

### 多核 `ShardedEngine` 扩展性（`acceptor-bench 1000 10000 8/16 sharded`）
*（全量 912 字段 `FIX44.xml` 严格校验 + `NoPartyIDs[1]` + `StreamWriter` 回报 + 真实 mmap 日志，单监听端口，1-in-flight TCP Ping-Pong。）*

| 配置 | 并发会话数 | p50 | p99 | p99.9 | 总吞吐 | 相对单核加速 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| **单核 `Engine` (`epoll`)** | 8 | 32.66 µs | 77.01 µs | 134.33 µs | 183,256 ord/s | 1.00× | **0** |
| **4 分片 `ShardedEngine` (`epoll`，绑核)** | 8 | 16.44 µs | 28.39 µs | 72.69 µs | 448,974 ord/s | **2.45×**（p99 降低 **2.71×**） | **0** |
| **4 分片 `ShardedEngine` (`epoll` + `hybrid_backoff`，绑核)** | 8 | **16.26 µs** | **21.85 µs** | **30.33 µs** | **464,869 ord/s** | **2.54×**（p99 降低 **3.52×**） | **0** |
| **4 分片 `ShardedEngine` (`io_uring` + `hybrid_backoff`，绑核)** | 8 | 18.82 µs | 24.30 µs | 35.87 µs | 404,830 ord/s | **2.21×**（p99 降低 **3.17×**） | **0** |
| **单核 `Engine` (`epoll`)** | 16 | 87.32 µs | 204.76 µs | 330.57 µs | 153,667 ord/s | 1.00× | **0** |
| **4 分片 `ShardedEngine` (`epoll`，绑核)** | 16 | 36.09 µs | 72.23 µs | 335.87 µs | 415,303 ord/s | **2.70×**（p99 降低 **2.83×**） | **0** |
| **4 分片 `ShardedEngine` (`epoll` + `hybrid_backoff`，绑核)** | 16 | **33.22 µs** | 57.71 µs | 214.50 µs | **467,875 ord/s** | **3.04×**（p99 降低 **3.55×**） | **0** |
| **4 分片 `ShardedEngine` (`io_uring` + `hybrid_backoff`，绑核)** | 16 | 35.96 µs | **56.19 µs** | **74.81 µs** | 428,078 ord/s | **2.79×**（p99.9 降低 **4.42×**） | **0** |

> **选型建议**：`epoll` 零外部依赖且通用；`busy_poll` 适合独占核追求单会话最低延迟；`io_uring` 默认通过 `IORING_REGISTER_FILES`（`IOSQE_FIXED_FILE`）注册活跃套接字并批量提交异步 `RECV`/`SEND`，在不空烧 CPU 的前提下在高并发会话场景显著收敛 `p99.9` 尾延迟。

---

## 4. NimbleFIX vs QuickFIX 1.16.0 同口径对比（`quickfix-parity-bench`）

复现命令：
```sh
git submodule update --init --recursive
cmake --build build-cmake --target quickfix-parity-bench -j
./build-cmake/quickfix-parity-bench 1000 5000 schemas/standard/FIX44.xml
```

### 同口径对齐条件

| 维度 | NimbleFIX | QuickFIX 1.16.0 |
| :--- | :--- | :--- |
| **二进制 / 编译器** | 同一可执行文件，GCC 16.2.1 `-O3`（`-std=c++20`） | 同一可执行文件，GCC 16.2.1 `-O3`（`-std=c++17`） |
| **时钟与分配钩子** | `CLOCK_MONOTONIC` + 统一 `-Wl,--wrap={malloc,calloc,realloc,aligned_alloc,posix_memalign}` 与全局 `operator new/delete` | 完全一致 |
| **FIX 字典与一致性门禁** | 全量 912 字段 `schemas/standard/FIX44.xml`，`ValidationLevel::strict`（Header + Trailer + Body + 分区顺序，计时前执行 12 组通过/拒绝一致性门禁）+ `check_sending_time = true`（`DirectInitiator` 与 `Engine` 均启用 120 s 偏差检查） | 同一 `schemas/standard/FIX44.xml`，`UseDataDictionary=Y`，全严格校验 + `CheckLatency=Y`、`MaxLatency=120` |
| **订单与回报负载** | `NewOrderSingle`（7 标量 + `NoPartyIDs[1]`：`448`/`447`/`452`）与 11 字段 `ExecutionReport` | 字段与重复组完全一致 |
| **持久化** | 分段 `MAP_SHARED` mmap 日志 + SSE4.2 CRC32C（OS 页缓存，无 `fsync`） | `FIX::FileStore`（`PersistMessages=Y`，OS 页缓存，无 `fsync`） |
| **日志输出** | 关闭 | 关闭 |
| **TCP 对端** | 中立原始 TCP Loopback 对端（`127.0.0.1`，`TCP_NODELAY=1`） | 同一对端 |

### 实测结果（1000 预热 / 5000 样本）

| 测试项 | NimbleFIX (p50 / p99 / 堆分配) | QuickFIX 1.16.0 (p50 / p99 / 堆分配) | 加速比 (p50) |
| :--- | :--- | :--- | ---: |
| **Suite 1：Codec 编码**（`StreamWriter`） | **151 ns** / **161 ns** / **0.00**（6.22M/s） | 1,302 ns / 1,343 ns / 19.00（765k/s） | **8.62×** |
| **Suite 1：Codec 编码**（`Fixed`） | **301 ns** / **341 ns** / **0.00**（3.27M/s） | 1,302 ns / 1,343 ns / 19.00（765k/s） | **4.33×** |
| **Suite 2：解析 + 全量 `FIX44.xml` 严格校验 + 读取** | **311 ns** / **331 ns** / **0.00**（3.15M/s） | 2,394 ns / 2,725 ns / 15.00（411k/s） | **7.70×** |
| **Suite 3：TCP Initiator Ping-Pong RTT**（`DirectInitiator`） | **8.79 µs** / **13.18 µs** / **0.00**（106k rt/s） | 23.56 µs / 32.44 µs / 35.06（42.4k rt/s） | **2.68×** |
| **Suite 3：TCP Initiator Ping-Pong RTT**（`Engine busy_poll`） | **10.30 µs** / **17.65 µs** / **0.00**（86.2k rt/s） | 23.56 µs / 32.44 µs / 35.06（42.4k rt/s） | **2.29×** |
| **Suite 3：TCP Initiator Ping-Pong RTT**（`Engine epoll`） | **18.47 µs** / **22.95 µs** / **0.00**（54.8k rt/s） | 23.56 µs / 32.44 µs / 35.06（42.4k rt/s） | **1.28×** |
| **Suite 4：TCP Acceptor Turnaround RTT**（`Engine busy_poll`） | **9.21 µs** / **14.78 µs** / **0.00**（92.9k ord/s） | 21.46 µs / 35.23 µs / 37.02（42.2k ord/s） | **2.33×** |
| **Suite 4：TCP Acceptor Turnaround RTT**（`Engine epoll`） | **11.30 µs** / **20.75 µs** / **0.00**（76.1k ord/s） | 21.46 µs / 35.23 µs / 37.02（42.2k ord/s） | **1.90×** |
| **Suite 5：单批 32 笔同时到达爆发**（`DirectInitiator::send()`，`Burst->Recv`） | **51.78 µs** / **101.74 µs** / **0.00**（323k ord/s） | 193.79 µs / 413.54 µs / 28.06（82.6k ord/s） | **3.74×** |
| **Suite 5：单批 32 笔同时到达爆发**（`enqueue_stream` + `sendmsg`，`Burst->Recv`） | **13.62 µs** / **18.57 µs** / **0.00**（**1.64M ord/s**） | 193.79 µs / 413.54 µs / 28.06（82.6k ord/s） | **14.18×**（吞吐 **19.4×**） |

---

## 5. Chronicle 级上限、冷缓存预热、高并发与长稳套件（`chronicle-bench`）

复现命令：
```sh
cmake --build build-cmake --target chronicle-bench -j
./build-cmake/chronicle-bench
```

### Suite 1 & 2：日志驱动字典裁剪（`--from-fix-log`）、专线配置上限与 Raw TCP 扣减（`20,000` 样本）

| 测试项 | p50 | p99 | p99.9 | p99.99 | 吞吐 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: |
| **独立解析 + 严格校验 + 视图读取**（全量 912 字段 `FIX44.xml`，`csum=ON`） | **270.0 ns** | **290.0 ns** | 541.0 ns | 2.69 µs | 3,434,874 msgs/s | **0** |
| **独立解析 + 严格校验 + 视图读取**（日志裁剪 `FIX44`，`csum=OFF, ns`） | **260.0 ns** | **271.0 ns** | **481.0 ns** | 3.12 µs | **3,594,399 msgs/s** | **0** |
| **Pre-TCP `DirectInitiator` 完整会话往返**（全量 `FIX44.xml` + mmap 日志） | **641.0 ns** | **932.0 ns** | 2.84 µs | 8.69 µs | **1,510,069 rt/s** | **0** |
| **非阻塞 Raw TCP Loopback Echo 基线**（`180B -> 200B`，`TCP_NODELAY`） | 4.42 µs | 7.31 µs | 8.35 µs | 15.56 µs | 219,578 rt/s | **0** |
| **`DirectInitiator<fix44_pruned>` TCP Ping-Pong RTT**（`csum=OFF, ns` + mmap 日志） | **5.96 µs** | **8.83 µs** | **10.23 µs** | **15.04 µs** | **163,531 rt/s** | **0** |

*扣除内核 Raw TCP Loopback 耗时后，收发双端合计 FIX 编解码 + 校验 + mmap 日志净附加开销仅 **1.54 µs p50**（单边约 **770 ns**）。*

### Suite 3：冷缓存稀疏到达 vs `warmup_stream` / `warmup_inbound`（`400` 笔稀疏发单，8 MiB LLC + 256 函数 L1i/BTB 污染）

| 模式 | p50 | p99 | p99.9 | PMU `cache_misses` / 400 笔 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| **冷缓存稀疏到达**（信号前不预热） | 1,944 ns | 9,097 ns | 15,439 ns | 369,207（923/笔） | **0** |
| **Dry-Run 预热保护**（`warmup_stream` + `warmup_inbound`） | **1,343–1,773 ns** | **4,027–4,799 ns**（快 **1.9–3.2×**） | **6,752–7,053 ns**（快 **2.2×**） | **213,443**（**-42.2%**） | **0** |

### Suite 4、5 & 6：定时 40k/s 开放循环、200 并发活跃会话、百万吞吐与跨段轮转 Soak

| 场景 | p50 | p99 | p99.9 | p99.99 | 持续速率 | 堆分配 |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: |
| **Suite 4：定时开放循环 `40,000 ord/s`（`80k wire msgs/s`）**（`DirectInitiator`，无 CO `t_sched -> recv`） | **6.83 µs** | **9.92 µs** | **15.15 µs** | 36.38 µs | 40,001 ord/s | **0** |
| **Suite 5A：单端口 `200` 并发活跃 TCP 会话**（4 分片 `ShardedEngine`） | **20.92 µs** | **39.63 µs** | **55.57 µs** | **68.82 µs** | **360,592 ord/s**（721k msgs/s） | **0** |
| **Suite 5B：多核分片流水线高压吞吐**（8 分片 `ShardedEngine`，16 会话，批大小 64） | **3.38 µs**/笔 | **8.80 µs**/笔 | 37.74 µs | 76.90 µs | **3,892,842 ord/s**（**779 万 msgs/s**） | **0** |
| **Suite 6A：跨段轮转 Soak —— 同线程同步 `poll_maintenance()`**（`12k` 往返，`64 KiB` 段，约 95 次轮转） | 53.29 µs | 171.39 µs | 463.84 µs | 774.47 µs（`max 1,078 µs`） | 17,683 rt/s | **0** |
| **Suite 6B：跨段轮转 Soak —— `journal_async_maintenance=true`**（`12k` 往返，约 95 次轮转） | **1.90–2.14 µs** | **3.59–4.08 µs**（降低 **42×**） | **5.39–5.42 µs** | **10.88–12.79 µs**（`max 51.5 µs`） | **517,728 rt/s** | **0** |
