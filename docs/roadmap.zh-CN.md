# NimbleFIX 演进路线图

[English](roadmap.md) | **简体中文**

本文档记录 NimbleFIX 的工程演进优先级与技术边界。

> 相关文档：[使用手册](user-guide.zh-CN.md) · [架构设计](architecture.zh-CN.md) · [支持边界矩阵](session-support.zh-CN.md) · [性能基准](benchmarks.zh-CN.md)

---

## 对标定位与演进原则

- **超越 QuickFIX，对标一线低延迟引擎**：QuickFIX 因普及度高且开源，仅作为协议互通门禁与开源基线参考；NimbleFIX 的真实性能与工程标杆是 **Chronicle FIX** 及一线商业 C++ FIX 引擎（如 OnixS），同时发挥原生 C++20 零 GC/JIT 抖动、轻量可嵌入（`nimblefix_core` 约 336 KB）的结构优势。
- **极致低延迟热路径优先**：优先打穿单会话 / 买方微架构极限（百纳秒级单遍编解码、全生命周期严格零堆分配、冷缓存低尾延迟与高压基准自证），再向多会话网关动态运维与外围高可用套件扩展。
- **严守按需分层与实测准入**：核心热路径不掺入平台级臃肿特性；依赖专用硬件（如特定内核旁路网卡）的能力须具备真实硬件测试条件后再引入，不做未经验证的盲写。

---

## Phase 3 [Done]：极致低延迟热路径与 Chronicle 级基准自证

目标已达成：将全量字典严格入站解析压降至 **260–270 ns** 量级，彻底清零分段切换堆分配，提供稀疏发单零副作用缓存预热与 Linux `io_uring` 注册固定文件优化，并落地 6 大套件的 `chronicle-bench` 高压/长稳基准体系。

### 3.1 [Done] 单遍融合解析器 + Expected-Order 预测快路径
- **落地实现**：
  - **SIMD 分帧与值扫描**：引入 SSE2 `_mm_sad_epu8` 双累加器向量化校验和、`parse_flat_verified` 已分帧 `8=/9=/35=` 与 `10=` 快速直通、1–4 位 Tag 展开词法解析、SSE2 16 字节可打印 ASCII+`SOH` 同步扫描（零额外遍历标记 `ascii_verified`）、按小数点切分的 `Decimal` 快路径、无循环分支 `is_valid_utc_timestamp` 及按会话缓存 `YYYYMMDD` 纪元毫秒前缀的 `UtcDayCache`。
  - **Expected-Order 与 O(1) LUT 单遍编译校验器**：`nimblefix-schema-gen` 生成紧凑 `CompiledSchemaPlan` 表，结合 `consteval` O(1) Tag 偏移查找表、按字典顺序或 `--from-fix-log` 生产日志统计转移序预测的 `next_expected` 游标、128 位单字符枚举掩码与单遍会话头/尾校验（省去二次遍历）。
- **实测结果**：全量 912 字段 `FIX44.xml` 严格解析 + 校验 + `NoPartyIDs[1]` 强类型读取从 **411 ns** 压降至 **270 ns p50**（日志裁剪字典 **260 ns p50**，**0 分配**，快于 QuickFIX **7.7–8.2×**）；`DirectInitiator` 纯引擎往返总预算降至 **641–751 ns p50**；Pre-TCP `SessionDriver` Acceptor 往返从 **962 ns** 降至 **781 ns p50**。

### 3.2 [Done] 清零 Journal 分段切换分配与可选后台段维护
- **落地实现**：
  - 使用栈上 `FixedPathBuffer` 格式化 `.ckp` / `.segN` / `.tmp` 路径、预保留复用 `checkpoint_buffer_` 并单遍过滤过期段索引、跨轮转回收复用 `std::shared_ptr<Segment>` 对象。
  - 新增可选 `JournalConfig::async_maintenance`（`DirectInitiatorConfig::journal_async_maintenance` / `StorageConfig::async_maintenance`），在严格保持“先原子写 `.ckp`、后 `unlink` 旧段”崩溃安全顺序的前提下，将检查点落盘、备用段 `open`/`fallocate`/`mmap` 与旧段 `unlink` 卸载至后台线程。
- **实测结果**：在 20k–160k 笔多会话 `acceptor-bench` 与连续 ~95 次段轮转的 `chronicle-bench` Soak 压测中实现全生命周期严格 **`0` 次堆分配（`0.0000 alloc/order`）**；开启 `async_maintenance` 后，跨段轮转 Soak 的 `p99` 从 **171.4 µs** 降至 **3.59–4.08 µs**（降低 **42×**），`max` 从 **1,078 µs** 降至 **51.5–57.3 µs**。

### 3.3 [Done] 超大字典（如未裁剪 `FIX50SP2.xml`）快路径全覆盖
- **落地实现**：以表驱动+编译期 LUT 的紧凑 `CompiledSchemaPlan` 替代巨型展开 `switch(tag)` 代码生成，彻底移除重复组超过 128 棵时仅覆盖 20 种消息的 `kCoreFastAppMsgTypes` 限制。
- **实测结果**：未裁剪 `FIXT11.xml + FIX50SP2.xml` 的全部 **164 种消息与约 1,100 个重复组** 100% 走单遍快路径并构建 O(1) `ParsedFieldIndex` 索引视图，无冷门消息性能断崖。

### 3.4 [Done] 冷稀疏发单预热（Dry-Run / Cache Warmup）与内核 `io_uring` 注册文件
- **落地实现**：
  - 在 `DirectInitiator` 与 `SessionDriver` 提供零堆分配、零副作用的 `warmup_stream<Message>()`、`warmup()` 与 `warmup_inbound()` 接口（完整演练 `StreamWriter` 编码、头部/时间戳拼装、SSE2 校验和与入站解析/校验流水线，不推进 `MsgSeqNum`、不写 Journal、不触发套接字发送）。
  - 在 `IoUringBackend` 默认启用 `IORING_REGISTER_FILES`（`io_uring_register_files_sparse` 自动回退兼容）+ `IOSQE_FIXED_FILE` 槽位管理及基于 `user_data` 的异步取消（`IoBackendConfig::uring_register_files = true`）。
  - 标准非阻塞 POSIX 套接字可直接配合 `LD_PRELOAD=libonload.so` 运行于 Solarflare/AMD OpenOnload；可选原生 **TCPDirect（`zf`）** `IoBackend`（`IoBackendKind::tcpdirect`，`-DNIMBLEFIX_ENABLE_TCPDIRECT=ON` / `--tcpdirect=y`，含 `zft_zc_recv` 零拷贝接收、`zft_send_single` CTPIO 直发、ET-to-LT 就绪追踪与 `zf_waitable_fd_prime` 休眠唤醒）已完成实现与契约验证（待具备物理 Solarflare 网卡后进行实卡端到端实测与压测）。
- **实测结果**：在 8 MiB 数据缓存 + 256 函数指令缓存/分支预测污染的稀疏到达基准（`chronicle-bench`）中，周期性预热使 FIX 执行窗口硬件 `cache_misses` 下降 **42.2%**，稀疏发单 `p99` 降低 **1.9–3.2×**（`p99.9` 从 **14.8 µs** 降至 **6.1–7.1 µs**，**0 分配**）；单会话 `io_uring` Acceptor RTT 从 **14.00 µs** 降至 **11.72 µs p50**。

### 3.5 [Done] 对标 Chronicle FIX 口径的高压与长稳基准套件（`chronicle-bench`）
- **落地实现**：新增 `bench/chronicle_bench.cpp` 与 CMake `FIX_LOGS` 原生构建集成（`nimblefix_generate_schema(... FIX_LOGS ...)`），实测覆盖：
  - 非阻塞 Raw TCP Loopback Echo 基线（**4.42 µs p50**）对比 `DirectInitiator<fix44_pruned>` TCP RTT（**5.97 µs p50 / 8.83 µs p99**，收发双端合计 FIX + Journal 净开销仅 **1.55 µs**，**0 分配**）。
  - 单会话定时开放循环 **40,000 笔/秒**（**80,000 FIX 报文/秒**）无 Coordinated Omission `t_sched -> recv` RTT：**6.83 µs p50 / 9.92 µs p99 / 15.15 µs p99.9**（**0 分配**）。
  - 单端口 **200 并发活跃 TCP 会话**（4 分片 `ShardedEngine`：**20.92 µs p50 / 39.63 µs p99**，总吞吐 **360k ord/s = 721k msgs/s**，**0 分配**）及 **8 分片流水线高压吞吐**：持续达 **389 万笔订单/秒（779 万条 FIX 报文/秒，0 分配）**。

---

## Phase 4：实盘接入定制与网关动态控制面

### 4.1 [暂缓] 会话级动态管理帧钩子（对标 `SessionMessageProvider`）
- *（当前暂缓略过）* 支持在每次建连与断线重连构造 `Logon`（以及 `Logout`、`Reject` 等会话管理帧）时触发零分配/轻量定制回调，基于当次 `SendingTime` 与 `MsgSeqNum` 动态生成 HMAC-SHA256 / Ed25519 签名或动态口令（满足现代交易所与期货柜台的安全认证要求）。

### 4.2 [Done] 运行期动态会话管理、握手隔离与时区/多段日历
- **落地实现**：
  - **动态会话控制**：`Engine` 与 `ShardedEngine` 支持在不重启 Reactor 循环的前提下线程安全地运行期动态 `add_initiator()` / `add_acceptor()` / `remove_session()`，并提供 `activate_session()` / `deactivate_session()` 显式运维挂起态（`SessionSnapshot::deactivated`，挂起时优雅登出现有连接，禁止 Initiator 自动重连并拒绝入站 Acceptor Logon）。
  - **连接准入与握手隔离**：在原始 TCP `accept()` 阶段、TLS 握手与接收缓冲分配之前执行 `ListenerConfig::accept_filter`（预编译 IPv4/IPv6 CIDR `ip_allowlist`、全局及有界单 IP 令牌桶速率限制、`custom_filter` 回调，返回 `ErrorCode::access_denied` / `ErrorCode::rate_limited`）；新增 `SocketOptions::reuse_port`（`SO_REUSEPORT`）与 `ShardedEngineConfig::isolate_handshakes`（及 `handshake_cpu_core`），可将全部 TCP `accept()`、准入过滤、TLS 握手与首包 `Logon` 路由隔离至独立握手分片，消除开盘重连风暴对稳态交易分片的抖动。
  - **时区与多段交易日历**：扩展 `SessionSchedule` 支持 RFC 8536 二进制 TZif v1/v2/v3 IANA 时区解析（`SessionSchedule::timezone`，如 `"America/New_York"`、`"Europe/London"`、`"Asia/Shanghai"`，含自动夏令时切换与 POSIX TZ 规则尾缀）、跨天连续周窗口（`ScheduleWindow::weekly`）及多段链式窗口（`ScheduleWindow::chain_group` 在午休或日切维护间隙间共享同一逻辑 `window_id`），并同步接入 TOML CLI 配置。
- **实测结果**：全量 46 项 ASan+UBSan 契约测试（含 `p4_features_test` 覆盖 EST/EDT 夏令时、链式日内/周交易日历、CIDR 白名单/限流/自定义过滤、运行期热增删启停及 `ShardedEngine` 握手隔离）全部通过。

---

## Phase 5（可选外围生态）：跨机主备热备与运维工具链

为保持 `nimblefix_core` 精简纯粹，以下能力规划为**可选上层模块（Layer 3）或 CLI / 独立应用**：

### 5.1 [Done] 基于 `JournalTailer` 的 Primary-Standby 流式日志复制（可选 `nimblefix_ha`）
- **落地实现**：
  - **可选 Layer 3 模块（`nimblefix_ha` / `NimbleFIX::nimblefix_ha`）**：新增 `include/nimblefix/ha_replication.hpp` 与 `src/ha/replication.cpp`（CMake `NIMBLEFIX_ENABLE_HA` / xmake `--ha=y`），仅依赖 `nimblefix_core` 与 POSIX 线程，对核心库热路径零侵入。
  - **无锁异步与同步确认双模式（含保留水位同步）**：`JournalReplicationPrimary` 在独立后台线程通过只读 `O_RDONLY` `JournalTailer` 追尾主节点 `.nfxj` 日志，通过带硬件 CRC32C 校验的二进制 TCP 协议（`TCP_NODELAY`）流式推送全部 4 类日志记录（`inbound`、`outbound`、`delivery`、`epoch_reset`）及主端 `.ckp` 保留水位；默认 `ReplicationMode::async` 零热路径阻塞，可选 `ReplicationMode::sync_ack` 配合 `require_sync_ack()` / `wait_replicated_outbound()` / `wait_replicated_inbound()` / `wait_replicated_record()` / `wait_caught_up()`（即时唤醒并强制新一轮尾部扫描的同步屏障）。备端随主端水位自动推进 `set_retention_floor()` 回收旧段，支持超出有界容量数倍的长期持续复制。
  - **运维受控升主与对称角色翻转回切（`A -> B -> A`）**：`JournalReplicationStandby` 握手时上报本地已提交位点 `(epoch, next_inbound_seq, next_outbound_seq, completed_inbound_seq, session_key)`，按 `(epoch, seq)` 而非物理字节偏移映射 `dependency`；`promote(pre_promote_fence)` 支持先执行外部旧主隔离校验钩子（失败则中止升主且不释放锁），通过后再停流、刷写 checkpoint 并释放**备端本机** `LOCK_EX`（跨机旧主隔离须由外部部署/编排层保证）。原主节点修复后以 Standby 身份接入新主节点即可反向追平 `B -> A` 增量日志，确保回切后双向序列号与 `ResendRequest` 重传历史严格连续。
- **实测结果**：`ha-replication`（`tests/ha_replication_test.cpp`）在 ASan+UBSan 下全部通过，完整覆盖多段轮转 + `GapFill` + `epoch_reset` + 备节点断线重连幂等、`ReplicationMode::sync_ack` 阻塞/超时与 `identity_mismatch` 拦截，以及真实 FIX 4.4 在线主备切换与对称回切（`A -> B -> A`）全链路重传历史验证。

### 5.2 [Done] 人类可读日志检索 CLI、在线控制通道与网关样板
- **落地实现**：
  - **人类可读日志检索与实时追尾（`nimblefix query` / `nimblefix tail`）**：基于无锁 `JournalTailer` 与 `SchemaDescriptor` 实现 `tools/nimblefix/query.{hpp,cpp}`，支持组合 `--where` 布尔表达式（`&&`/`AND`、`||`/`OR`、`!`/`NOT`、括号、`has()`、`=`、`!=`、`~=`、`<`/`<=`/`>`/`>=` 精确 `Decimal` 比较与字典枚举名匹配如 `Side=BUY`）、消息/字段/枚举可读解码（如 `NewOrderSingle(D)`、`Side(54)=1(BUY)`）、NDJSON（`--json`）输出及实时 `--follow` / `tail` 追尾。
  - **本地运维控制通道（`nimblefix run --control-socket` + `nimblefix ctl`）**：新增 `tools/nimblefix/control_socket.{hpp,cpp}`（`0600` 权限 Unix Domain Socket，支持命令行 `--control-socket` 或 TOML `[engine] control_socket`），支持在线下发 `status`/`sessions`、`activate`、`deactivate`、`logout`、`reconnect`、`reset-seq`、`adjust-seq`、`remove-session`、TOML 配置热重载 `reload`（自动对比差异并在线调用 `add_initiator`/`add_acceptor`/`remove_session` 而不重启 Reactor）以及优雅 `stop`。
  - **独立路由与抄送参考应用**：在核心库之外新增 `examples/router_dropcopy.cpp`（`router-dropcopy-example --self-test`），基于 `ShardedEngine<FlatSchema, Inline>`（开启 `isolate_handshakes = true`）演示 `ExDestination`/`Symbol` Tag 规则路由、`ClOrdID` 反向回报路由，以及通过只读 `JournalTailer`（`O_RDONLY`）自动发现并实时抄送成交回报的零热路径开销 DropCopy 旁路进程。
- **实测结果**：扩展后的 `cli` 测试（覆盖 `query`、`tail` 以及在线 `run --control-socket` + `ctl` `status`/`deactivate`/`activate`/`reload` 新会话实时 Logon/`remove-session`/`stop`）与 `router-dropcopy` 端到端测试在 ASan+UBSan 下全部通过。

---

## 已完成里程碑归档（v0.4.0 基线）

### Phase 1 [Done]：单核亚微秒热路径基建
1. **[Done] 编译期生成 `switch(tag)` 单遍校验器与 O(1) 索引视图**：`nimblefix-schema-gen` 生成紧凑单遍校验函数与代际戳 `ParsedFieldIndex`；全量 912 字段 `FIX44.xml` 严格解析 + 校验 + 读取降至 **411 ns p50**（0 分配，快于 QuickFIX 5.7×）。
2. **[Done] 零中间拷贝流式编码器（`StreamWriter` / `send_stream`）**：直接写入目标缓冲或 `Journal::reserve()` 映射槽位，原生支持 `if`/`for`、`std::optional`、动态标准头 `w.header()` 与嵌套重复组；编码延迟 **110–150 ns p50**（0 分配，快于 QuickFIX 7.8×）。
3. **[Done] 亚毫秒时间戳（`ms` / `us` / `ns`）与可选跳过校验和**：支持每会话配置微秒/纳秒级时间戳与可信链路 `verify_checksum = false`（保留尾部帧语法检查）。
4. **[Done] 日志驱动的字典自动裁剪（`--from-fix-log`）**：扫描真实 SOH、竖线 `|` 或 `.nfxj` 日志自动裁剪未使用的业务消息与可选字段/重复组。

### Phase 2 [Done]：多核扩展、韧性与旁路可观测性
5. **[Done] Initiator 多节点主备自动切换（`ConnectionStrategy`）**：支持主备优先（`ordered`）与轮询（`round_robin`）、0 ms 立即切换备节点与指数退避。
6. **[Done] 多核 `ShardedEngine` 分片 Reactor 与 CPU 绑核**：单端口 Logon 路由移交、会话静态绑核与可配 `IdleStrategy`（4 分片 16 会话吞吐达 **447k ord/s**，`p99` 降低 **4.1×**）。
7. **[Done] 零热路径开销 `.nfxt` mmap 遥测与五阶段 HDR 延迟探针**：单写者无锁更新会话指标与 `read`/`parse`/`validate`/`journal`/`write` 纳秒级直方图，支持跨进程只读导出 JSON / Prometheus。
8. **[Done] 跨进程无锁 SPMC `JournalTailer` 与确定性历史回放（`JournalReplayer`）**：`O_RDONLY` 无锁追尾在线或离线 `.nfxj` 日志，支持全速、按原始 `SendingTime` 或倍速回放至回调或 TCP 端点。
9. **[Done] 同引擎异构多 Schema、联合 `FIXT11+FIX50SP2` 与 `UnexpectedFieldPolicy`**：支持单引擎内按会话绑定独立字典与 `reject` / `ignore_with_metric` / `passthrough` 未知字段策略。
10. **[Done] 生产运维控制与低延迟套接字调优**：支持时间窗边界自动重置（`reset_on_schedule_boundary`）、运行期线程安全 `request_logout` / `request_reconnect` / `request_sequence_reset` / `adjust_sequences` 及 `SocketOptions`（源地址绑定、`TCP_QUICKACK`、`SO_BUSY_POLL`、缓冲区大小）。

---

## 明确的核心库非目标（Non-Goals for Core）

- **自动选主分布式共识（Raft/Paxos）**：防脑裂主备容灾通过可选外围复制模块与受控切换解决，不耦合进 `nimblefix_core`。
- **内置 Web 管理控制台与非 FIX 二进制行情协议（如 ITCH）**：Web UI 可作为外部服务消费遥测与控制接口；非 FIX 协议属于独立协议库范畴。
