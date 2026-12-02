# NimbleFIX Roadmap

**English** | [简体中文](roadmap.zh-CN.md)

This document tracks the engineering priorities and architectural scope boundaries for NimbleFIX.

> Related docs: [User Guide](user-guide.md) · [Architecture](architecture.md) · [Support Matrix](session-support.md) · [Benchmarks](benchmarks.md)

---

## Target & Engineering Philosophy

- **Benchmarking beyond QuickFIX**: QuickFIX is retained only as an open-source protocol interoperability gate and legacy baseline. NimbleFIX's real engineering benchmark is **Chronicle FIX** and tier-1 commercial C++ FIX engines (such as OnixS), leveraging native C++20 determinism (zero GC/JIT/safepoint jitter) and a lean ~336 KB embeddable Layer 0 core (`nimblefix_core`).
- **Extreme low-latency hot path first**: Prioritize single-session / buy-side micro-architectural limits ( ~200 ns single-pass codec/validation, strict lifecycle-wide zero heap allocations, cold-cache tail latency, and Chronicle-grade high-load benchmarks) before expanding gateway control planes and optional high-availability add-ons.
- **Pay-only-for-what-you-use & hardware-verified changes**: Platform features never bloat Layer 0; hardware-specific kernel-bypass backends are added only when physical NIC hardware is available for end-to-end verification.

---

## Phase 3 [Done]: Extreme Low-Latency Hot Path & Chronicle-Grade Benchmarks

Goal achieved: Pushed full-dictionary strict inbound parsing into the **260–270 ns** regime, eliminated 100% of segment-rotation heap allocations, cut cold-cache sparse-arrival tail latency with dry-run warmup, enabled `io_uring` registered fixed files, and landed the 6-suite `chronicle-bench` high-load/soak harness.

### 3.1 [Done] Single-Pass Fused Parser & Expected-Order Fast Path
- **Implemented**:
  - **SIMD framing & value lexing**: SSE2 `_mm_sad_epu8` dual-accumulator checksum calculation, pre-framed `8=/9=/35=` & `10=` bypass in `parse_flat_verified`, unrolled 1–4 digit tag lexer, SSE2 16-byte printable+`SOH` scanner tracking `ascii_verified` at zero extra pass cost, split-at-dot `Decimal` parser, branch-free `is_valid_utc_timestamp`, and per-session `UtcDayCache` (`YYYYMMDD` epoch-ms prefix cache).
  - **Expected-Order & O(1) LUT single-pass validator**: `nimblefix-schema-gen` emits compact `CompiledSchemaPlan` tables with `consteval` O(1) tag-offset LUTs, Expected-Order speculative `next_expected` cursors (seeded from schema order or empirical `--from-fix-log` tag transitions), 128-bit ASCII char-enum masks, and single-pass header/trailer session tag validation.
- **Verified Result**: Full 912-field `FIX44.xml` strict parse + validate + typed `NoPartyIDs[1]` read dropped from **411 ns** to **270 ns p50** (**260 ns** on log-pruned `FIX44`, **0 allocs**, **7.7–8.2×** faster than QuickFIX); pure pre-TCP session round-trip budget (`DirectInitiator` outbound + inbound + mmap journal) dropped to **641–751 ns p50**; pre-TCP `SessionDriver` Acceptor turnaround dropped from **962 ns** to **781 ns p50**.

### 3.2 [Done] Zero Segment-Rotation Allocations & Optional Async Journal Maintenance
- **Implemented**:
  - Stack-allocated `FixedPathBuffer` for `.ckp` / `.segN` / `.tmp` paths, pre-reserved `checkpoint_buffer_` with single-pass segment filtering, and `std::shared_ptr<Segment>` recycling across segment rotations.
  - Optional `JournalConfig::async_maintenance` (`DirectInitiatorConfig::journal_async_maintenance` / `StorageConfig::async_maintenance`) offloading `.ckp` serialization/rename, spare `.seg` `open`/`fallocate`/`mmap`, and retired `.seg` `unlink` onto a background worker while preserving crash-safe `.ckp`-before-`unlink` ordering.
- **Verified Result**: Strict **`0` heap allocations (`0.0000 alloc/order`)** across 20k–160k multi-session `acceptor-bench` runs and 95-rotation `chronicle-bench` soak runs; `async_maintenance` cuts 95-rotation soak `p99` from **171.4 µs** to **3.59–4.08 µs** (**42×** lower) and `max` from **1,078 µs** to **51.5–57.3 µs**.

### 3.3 [Done] Full Fast-Path Coverage on Mega-Dictionaries (Unpruned `FIX50SP2.xml`)
- **Implemented**: Replaced per-message monolithic C++ `switch(tag)` code bloat with data-driven `CompiledSchemaPlan` + `validate_compiled_message` / `validate_compiled_group`, eliminating the legacy 20-message `kCoreFastAppMsgTypes` cap when `group_keys.size() > 128`.
- **Verified Result**: **100% of all 164 messages and ~1,100 repeating groups** in unpruned `FIXT11.xml + FIX50SP2.xml` now execute on the single-pass compiled fast path and populate O(1) `ParsedFieldIndex` views without performance cliffs.

### 3.4 [Done] Cold-Cache Dry-Run Warmup & Linux `io_uring` Registered Resources
- **Implemented**:
  - Zero-allocation, zero-side-effect `warmup_stream<Message>()`, `warmup()`, and `warmup_inbound()` on `DirectInitiator` and `SessionDriver` (exercising `StreamWriter` formatting, header/timestamp assembly, SSE2 checksum, and inbound parser/LUT/validator into scratch buffers without advancing `MsgSeqNum`, touching the journal, or writing to the socket).
  - Automatic `IORING_REGISTER_FILES` (`io_uring_register_files_sparse` with fallback) + `IOSQE_FIXED_FILE` slot management and `user_data` async cancellation in `IoUringBackend` (`IoBackendConfig::uring_register_files = true`).
  - Standard nonblocking POSIX sockets remain transparently compatible with Solarflare/AMD OpenOnload (`LD_PRELOAD=libonload.so`); optional native **TCPDirect (`zf`)** `IoBackend` (`IoBackendKind::tcpdirect`, `-DNIMBLEFIX_ENABLE_TCPDIRECT=ON` / `--tcpdirect=y`, zero-copy `zft_zc_recv`, CTPIO `zft_send_single`, ET-to-LT readiness tracking, and `zf_waitable_fd_prime` sleep integration) is implemented and contract-verified (pending physical Solarflare NIC end-to-end hardware benchmarking).
- **Verified Result**: Under 8 MiB LLC + 256-function L1i/BTB cache pollution (`chronicle-bench`), periodic `warmup_stream` + `warmup_inbound` cuts hardware `cache_misses` on the FIX execution path by **42.2%** and reduces sparse-arrival `p99` by **1.9–3.2×** (`p99.9` **14.8 µs -> 6.1–7.1 µs**, **0 allocs**). Single-session `io_uring` Acceptor RTT improved from **14.00 µs** to **11.72 µs p50**.

### 3.5 [Done] Chronicle-Grade High-Load & Soak Benchmark Suite (`chronicle-bench`)
- **Implemented**: Added `bench/chronicle_bench.cpp` and CMake `FIX_LOGS` integration (`nimblefix_generate_schema(... FIX_LOGS ...)`), covering:
  - Raw Non-Blocking TCP Loopback Echo (**4.42 µs p50**) vs `DirectInitiator<fix44_pruned>` TCP RTT (**5.97 µs p50 / 8.83 µs p99**, **1.55 µs** combined two-party FIX + journal overhead, **0 allocs**).
  - Paced Open-Loop **40,000 orders/s** (**80,000 wire msgs/s**) Coordinated-Omission-Free `t_sched -> recv` RTT: **6.83 µs p50 / 9.92 µs p99 / 15.15 µs p99.9** (**0 allocs**).
  - **200 concurrent active TCP sessions** on 1 shared `ShardedEngine` port (**20.92 µs p50 / 39.63 µs p99**, **360k ord/s = 721k wire msgs/s**, **0 allocs**) and **8-shard pipelined gateway throughput** reaching **3.89M orders/s** (**7.79M wire FIX msgs/s**, **0 allocs**).

---

## Phase 4: Production Venue Customization & Dynamic Gateway Control Plane

### 4.1 [Deferred] Dynamic Outbound Session/Admin Hooks (`SessionMessageProvider` Equivalent)
- *(Deferred for now)* Allow zero-allocation / lightweight per-message callbacks when constructing outbound `Logon` (and `Logout`/`Reject`) frames on every connect/reconnect attempt, enabling dynamic HMAC-SHA256 / Ed25519 signing over live `SendingTime` and `MsgSeqNum` values required by modern crypto and derivatives venues.

### 4.2 [Done] Runtime Dynamic Session Management, Accept Filtering & Timezone/Chained Schedules
- **Implemented**:
  - **Dynamic session lifecycle**: `Engine` and `ShardedEngine` now support thread-safe runtime `add_initiator()` / `add_acceptor()` / `remove_session()` without restarting reactor loops, plus operational pause controls `activate_session()` / `deactivate_session()` (`SessionSnapshot::deactivated` — gracefully logging out active connections, blocking initiator auto-reconnects, and rejecting inbound acceptor Logons while paused).
  - **Accept filtering & handshake isolation**: Raw TCP `accept()` now evaluates `ListenerConfig::accept_filter` (pre-parsed IPv4/IPv6 CIDR `ip_allowlist`, global and bounded per-IP token-bucket connection rate limits, and optional `custom_filter` hook) prior to pending queue allocation or TLS handshakes, returning `ErrorCode::access_denied` / `ErrorCode::rate_limited`. Added `SocketOptions::reuse_port` (`SO_REUSEPORT`) and `ShardedEngineConfig::isolate_handshakes` (+ `handshake_cpu_core`) to isolate TCP `accept()`, filtering, TLS handshakes, and `Logon` routing onto a dedicated handshake shard separate from steady-state trading shards.
  - **Timezone & chained schedules**: Extended `SessionSchedule` with RFC 8536 binary TZif v1/v2/v3 IANA timezone loading (`SessionSchedule::timezone`, e.g. `"America/New_York"`, `"Europe/London"`, `"Asia/Shanghai"`) with automatic DST & POSIX TZ footer support, multi-day continuous weekly windows (`ScheduleWindow::weekly`), and multi-segment chained windows (`ScheduleWindow::chain_group` sharing one logical `window_id` across intra-day breaks or weekly maintenance windows), plus full TOML CLI configuration support.
- **Verified Result**: All 46 ASan+UBSan contract tests (including `p4_features_test` covering EST/EDT DST transitions, chained intra-day/weekly schedules, CIDR allowlist/rate-limit/custom-filter rejection, live runtime add/deactivate/activate/remove/re-add, and `ShardedEngine` handshake isolation) pass cleanly.

---

## Phase 5 (Optional Layer 3 Ecosystem): Cross-Host Standby Replication & Tooling

To keep `nimblefix_core` lean, the following belong in **optional Layer 3 modules, CLI subcommands, or standalone applications**:

### 5.1 [Done] Primary-Standby `.nfxj` Journal Replication (Optional `nimblefix_ha`)
- **Implemented**:
  - **Optional Layer 3 module (`nimblefix_ha` / `NimbleFIX::nimblefix_ha`)**: Added `include/nimblefix/ha_replication.hpp` and `src/ha/replication.cpp` (CMake `NIMBLEFIX_ENABLE_HA` / xmake `--ha=y`, linking only `nimblefix_core` + POSIX threads with zero hot-path overhead on `nimblefix_core`).
  - **Lock-free async & sync-ack modes with retention synchronization**: `JournalReplicationPrimary` tails Primary's `.nfxj` journal via `O_RDONLY` `JournalTailer` on a dedicated background thread and streams CRC32C-verified binary frames (all 4 `RecordKind`s: `inbound`, `outbound`, `delivery`, `epoch_reset`, plus Primary `.ckp` retention watermarks) over nonblocking TCP (`TCP_NODELAY`) to Standby (`ReplicationMode::async` by default, or `ReplicationMode::sync_ack` with `require_sync_ack()` / `wait_replicated_outbound()` / `wait_replicated_inbound()` / `wait_replicated_record()` / `wait_caught_up()` fresh-scan barrier). Standby mirrors Primary's retention watermark via `set_retention_floor()` so long-running bounded-capacity replication reclaims sealed segments in lockstep with Primary.
  - **Operator-controlled promotion & symmetric failback (`A -> B -> A`)**: `JournalReplicationStandby` negotiates its exact committed cursor `(epoch, next_inbound_seq, next_outbound_seq, completed_inbound_seq, session_key)` on handshake, maps inbound `dependency` records by `(epoch, seq)` rather than physical segment offsets, and supports optional `pre_promote_fence` verification before stopping local replication, flushing checkpoints, and releasing Standby's local `LOCK_EX` (cross-host fencing of the former Primary remains the responsibility of the external orchestration layer). Reverse `.nfxj` catch-up (`B -> A`) preserves full sequence continuity and `ResendRequest` history across failback.
- **Verified Result**: `ha-replication` test (`tests/ha_replication_test.cpp`) passes cleanly under ASan+UBSan, verifying multi-segment rotation + `GapFill` + `epoch_reset` + Standby reconnect idempotency, `ReplicationMode::sync_ack` blocking/timeout + `identity_mismatch` rejection, and full live FIX 4.4 end-to-end failover & symmetric failback (`A -> B -> A`) with unbroken `ResendRequest` history.

### 5.2 [Done] Human-Readable Journal Query CLI, Live Control Socket & Reference Router
- **Implemented**:
  - **Human-readable journal query & live tail (`nimblefix query` / `nimblefix tail`)**: Added `tools/nimblefix/query.{hpp,cpp}` on top of lock-free `JournalTailer` + `SchemaDescriptor`, supporting compound `--where` boolean expressions (`&&`/`AND`, `||`/`OR`, `!`/`NOT`, parentheses, `has()`, `=`, `!=`, `~=`, `<`/`<=`/`>`/`>=` with exact `Decimal` comparison and schema enum description matching such as `Side=BUY`), human-readable message/field/enum decoding (`NewOrderSingle(D)`, `Side(54)=1(BUY)`), NDJSON (`--json`) output, and live `--follow` / `tail` streaming.
  - **Local control socket (`nimblefix run --control-socket` + `nimblefix ctl`)**: Added `tools/nimblefix/control_socket.{hpp,cpp}` (`0600` Unix domain socket, configurable via `--control-socket` or `[engine] control_socket` in TOML) exposing runtime `status`/`sessions`, `activate`, `deactivate`, `logout`, `reconnect`, `reset-seq`, `adjust-seq`, `remove-session`, live TOML `reload` (diffing and dynamically calling `add_initiator`/`add_acceptor`/`remove_session` without restarting the reactor), and graceful `stop`.
  - **Standalone reference FIX Router & DropCopy gateway**: Added `examples/router_dropcopy.cpp` (`router-dropcopy-example --self-test`) outside `nimblefix_core`, combining `ShardedEngine<FlatSchema, Inline>` (`isolate_handshakes = true`), `ExDestination`/`Symbol` tag-rule routing + `ClOrdID` reverse `ExecutionReport` routing, and a zero-hot-path-impact out-of-band DropCopy sidecar auto-discovering and tailing client `.nfxj` journals via `JournalTailer` (`O_RDONLY`).
- **Verified Result**: Extended `cli` test (covering `query`, `tail`, and live `run --control-socket` + `ctl` `status`/`deactivate`/`activate`/`reload` + live Logon/`remove-session`/`stop`) and `router-dropcopy` end-to-end test pass cleanly under ASan+UBSan.

---

## Completed Milestones Archive (v0.4.0 Baseline)

### Phase 1 [Done]: Single-Core Sub-Microsecond Hot Path
1. **[Done] Generated `switch(tag)` Inbound Validator & O(1) Indexed View**: `nimblefix-schema-gen` emits single-pass `fast_validate_message` + generation-stamped `ParsedFieldIndex`; full 912-field `FIX44.xml` strict parse + validate + read reached **411 ns p50** (0 alloc, 5.7× faster than QuickFIX).
2. **[Done] Zero-Intermediate-Copy Streaming Encoder (`StreamWriter` / `send_stream`)**: Writes directly into wire buffers or `Journal::reserve()` slots with native `if`/`for`, `std::optional`, dynamic `w.header()`, and nested repeating groups (**110–150 ns p50**, 0 alloc, 7.8× faster than QuickFIX).
3. **[Done] Sub-Millisecond Timestamps (`ms` / `us` / `ns`) & Optional Checksum Bypass**: Per-session `TimestampPrecision` and `verify_checksum = false` (retaining framing syntax checks).
4. **[Done] Log-Driven Schema Optimization (`--from-fix-log`)**: Prunes unobserved messages and optional fields/groups from SOH, pipe-delimited `|`, or `.nfxj` logs.

### Phase 2 [Done]: Multi-Core Scalability, Resilience & Observability
5. **[Done] Initiator Multi-Endpoint Failover (`ConnectionStrategy`)**: Ordered primary/backup and round-robin failover with immediate standby switch and exponential backoff.
6. **[Done] `ShardedEngine` Multi-Core Scaling & Core Affinity**: Single-port Logon-routed socket handoff across pinned reactor shards with `IdleStrategy` (**447k ord/s** across 16 sessions on 4 shards, **4.1× lower p99**).
7. **[Done] Zero-Hot-Path-Impact `.nfxt` Telemetry & Stage Histograms**: Lock-free single-writer session counters and 5 stage nanosecond HDR histograms (`read`/`parse`/`validate`/`journal`/`write`) with JSON / Prometheus export.
8. **[Done] Cross-Process SPMC `JournalTailer` & Deterministic `JournalReplayer`**: Lock-free `O_RDONLY` live/offline tailing and full-speed / `SendingTime`-paced replay to callbacks or TCP endpoints.
9. **[Done] Heterogeneous Multi-Schema Engine, Combined `FIXT11+FIX50SP2` & `UnexpectedFieldPolicy`**: Per-session schema binding and `reject` / `ignore_with_metric` / `passthrough` policies.
10. **[Done] Operational Production Controls & Low-Latency Socket Tuning**: Opt-in `reset_on_schedule_boundary`, thread-safe `request_logout` / `request_reconnect` / `request_sequence_reset` / `adjust_sequences`, and `SocketOptions` (`local_bind_ip`/`port`, `TCP_QUICKACK`, `SO_BUSY_POLL`, buffer sizes).

---

## Explicit Non-Goals for Core

- **Automatic distributed leader election (Raft/Paxos)**: Cross-host HA belongs in an optional Layer 3 replication module with controlled promotion to avoid split-brain complexity inside `nimblefix_core`.
- **Built-in Web Management UI & Non-FIX Binary Protocols (e.g., ITCH)**: Out-of-process tools can consume the telemetry and control interfaces; non-FIX market-data protocols belong in separate libraries.
