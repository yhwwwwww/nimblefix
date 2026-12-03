#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <nimblefix/journal.hpp>
#include <nimblefix/protocol.hpp>
#include <nimblefix/status.hpp>
#include <nimblefix/tcp_transport.hpp>

namespace nimblefix::ha {

// Computes the exact collision-free session key format used uniformly by
// DirectInitiator, Engine, ShardedEngine, and SessionDriver.
[[nodiscard]] std::string session_key(FixVersion version,
                                      std::string_view local_comp_id,
                                      std::string_view remote_comp_id,
                                      std::string_view qualifier = {});

// Computes the exact segmented .nfxj journal path used by DirectInitiator, Engine,
// ShardedEngine, and SessionDriver under `storage_directory` for `session_key`.
[[nodiscard]] std::filesystem::path session_journal_path(
    const std::filesystem::path& storage_directory,
    std::string_view session_key);

enum class ReplicationMode : std::uint8_t {
    // Default: dedicated background thread tails Primary's .nfxj journal via lock-free O_RDONLY
    // JournalTailer, adding zero hot-path latency or locking overhead to the trading engine.
    async = 0,
    // Synchronous replica-ack mode: callers invoke require_sync_ack() / wait_replicated_*()
    // to block until Standby has persisted and CRC32C-committed the replicated record locally.
    sync_ack = 1,
};

struct PrimaryReplicationConfig {
    // Full path to the Primary session's .nfxj journal file.
    std::filesystem::path journal_path{};
    // Optional expected session_key (empty = auto-detect from .nfxj manifest once created).
    std::string session_key{};
    // TCP bind address for Standby sink connections.
    std::string bind_host{"0.0.0.0"};
    // TCP bind port (0 = OS-assigned ephemeral port, queryable via bound_endpoint()).
    std::uint16_t bind_port{0};
    ReplicationMode mode{ReplicationMode::async};
    // Idle polling interval (ms) when tailer is caught up to Primary's live head.
    std::uint32_t poll_interval_ms{1};
    // Keepalive heartbeat interval (ms).
    std::uint32_t heartbeat_interval_ms{1000};
    // Verify hardware CRC32C when tailing Primary's local journal.
    bool verify_crc{true};
};

struct PrimaryReplicationStatus {
    bool running{false};
    bool standby_connected{false};
    std::uint32_t primary_epoch{1};
    std::uint64_t replicated_records{0};
    std::uint64_t acked_records{0};
    std::uint32_t acked_epoch{1};
    std::uint64_t acked_inbound_seq{0};
    std::uint64_t acked_outbound_seq{0};
    std::uint64_t acked_completed_inbound_seq{0};
    RecordId acked_source_record_id{0};
    RecordId latest_source_record_id{0};
    std::size_t tracked_inbound_dependencies{0};
    Status last_error{};
};

// Primary-side lock-free .nfxj journal stream server (optional Layer 3 module `nimblefix_ha`).
// Tails the Primary's segmented .nfxj journal using O_RDONLY JournalTailer and streams every
// committed record (inbound, outbound, delivery, epoch_reset) plus Primary retention watermarks
// over a CRC32C-framed TCP stream to a connected Standby sink.
class JournalReplicationPrimary {
public:
    JournalReplicationPrimary() noexcept;
    JournalReplicationPrimary(const JournalReplicationPrimary&) = delete;
    JournalReplicationPrimary& operator=(const JournalReplicationPrimary&) = delete;
    JournalReplicationPrimary(JournalReplicationPrimary&&) noexcept;
    JournalReplicationPrimary& operator=(JournalReplicationPrimary&&) noexcept;
    ~JournalReplicationPrimary();

    [[nodiscard]] static Result<JournalReplicationPrimary> start(
        PrimaryReplicationConfig config) noexcept;

    void stop() noexcept;

    [[nodiscard]] TcpEndpoint bound_endpoint() const noexcept;
    [[nodiscard]] ReplicationMode mode() const noexcept;
    [[nodiscard]] PrimaryReplicationStatus status() const noexcept;

    // Blocks until Standby has persisted and acknowledged at least `(epoch, outbound_seq)`
    // (or any higher epoch). Returns ErrorCode::write_stalled on timeout or engine_stopped if stopped.
    [[nodiscard]] Status wait_replicated_outbound(std::uint32_t epoch,
                                                  std::uint64_t outbound_seq,
                                                  std::uint32_t timeout_ms) const noexcept;

    // Blocks until Standby has persisted and acknowledged at least `(epoch, inbound_seq)`
    // (or any higher epoch).
    [[nodiscard]] Status wait_replicated_inbound(std::uint32_t epoch,
                                                 std::uint64_t inbound_seq,
                                                 std::uint32_t timeout_ms) const noexcept;

    // Blocks until Standby has persisted and acknowledged the given Primary RecordId.
    [[nodiscard]] Status wait_replicated_record(RecordId source_id,
                                                std::uint32_t timeout_ms) const noexcept;

    // Synchronization barrier: immediately wakes the replication thread, forces a fresh
    // JournalTailer scan to the live head committed prior to this call, streams any pending
    // records, and blocks until Standby has persisted and acknowledged through that head.
    // For planned switchover, stop Primary writes first so no new records arrive concurrently.
    [[nodiscard]] Status wait_caught_up(std::uint32_t timeout_ms) const noexcept;

    // Mode-aware sync-ack helper: returns immediately in ReplicationMode::async, or waits for
    // Standby persistence acknowledgement in ReplicationMode::sync_ack.
    [[nodiscard]] Status require_sync_ack(std::uint32_t epoch,
                                          std::uint64_t outbound_seq,
                                          std::uint32_t timeout_ms) const noexcept;

private:
    struct Impl;
    explicit JournalReplicationPrimary(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_{};
};

struct StandbyReplicationConfig {
    // Full path to the Standby session's local .nfxj journal file.
    // For Engine/ShardedEngine/DirectInitiator failover, use ha::session_journal_path(storage_dir, key).
    std::filesystem::path journal_path{};
    // Session key (must match Primary's session_key).
    std::string session_key{};
    // Primary replication server endpoint.
    TcpEndpoint primary_endpoint{};
    std::size_t capacity_bytes{16U * 1024U * 1024U};
    std::size_t max_records{65'536};
    std::size_t segment_bytes{1024U * 1024U};
    std::size_t max_segments{0};
    // Optional local outbound retention window on Standby (0 = mirror Primary's retention watermark).
    // When non-zero, Standby keeps at least the most recent `retain_outbound_messages` outbound
    // records and advances retention once Primary's watermark allows (or independently when set).
    std::size_t retain_outbound_messages{0};
    // Reconnect delay (ms) after connection loss or Primary restart.
    std::uint32_t reconnect_delay_ms{100};
    std::uint32_t connect_timeout_ms{5000};
    // Publish a Standby checkpoint every N applied records (0 = only on promote/stop/retention).
    std::uint32_t checkpoint_every_records{256};
};

struct StandbyReplicationStatus {
    bool running{false};
    bool connected{false};
    bool promoted{false};
    std::uint32_t epoch{1};
    std::uint64_t next_inbound_seq{1};
    std::uint64_t next_outbound_seq{1};
    std::uint64_t completed_inbound_seq{0};
    std::uint64_t lowest_retained_outbound_seq{1};
    std::uint64_t applied_records{0};
    std::uint64_t skipped_duplicates{0};
    Status last_error{};
};

struct StandbyPromotionResult {
    std::filesystem::path journal_path{};
    std::string session_key{};
    std::uint32_t epoch{1};
    std::uint64_t next_inbound_seq{1};
    std::uint64_t next_outbound_seq{1};
    std::uint64_t completed_inbound_seq{0};
    std::uint64_t applied_records{0};
};

// Standby-side .nfxj journal sink (optional Layer 3 module `nimblefix_ha`).
// Connects to a Primary replication stream, negotiates its exact last committed cursor
// (supporting both cold start and reverse failback catch-up B -> A), applies records and
// Primary retention watermarks idempotently into Standby's local .nfxj journal, and supports
// operator-controlled promotion via promote().
//
// Operational fencing contract: `nimblefix_ha` intentionally does NOT implement distributed
// leader election (Raft/Paxos). `promote()` only stops local replication, flushes Standby's
// checkpoint, and releases Standby's local LOCK_EX file lock. To guarantee single-primary
// safety across hosts, the deployment/orchestration layer MUST fence or stop the former
// Primary (preventing it from writing or reconnecting to venues/clients) and confirm the
// desired replicated cursor before promoting—optionally enforced via `pre_promote_fence`.
class JournalReplicationStandby {
public:
    JournalReplicationStandby() noexcept;
    JournalReplicationStandby(const JournalReplicationStandby&) = delete;
    JournalReplicationStandby& operator=(const JournalReplicationStandby&) = delete;
    JournalReplicationStandby(JournalReplicationStandby&&) noexcept;
    JournalReplicationStandby& operator=(JournalReplicationStandby&&) noexcept;
    ~JournalReplicationStandby();

    [[nodiscard]] static Result<JournalReplicationStandby> start(
        StandbyReplicationConfig config) noexcept;

    // Operator-controlled promotion:
    // 1. If `pre_promote_fence` is provided, invokes it first to verify external Primary fencing.
    //    If it returns a non-OK Status, promotion aborts immediately and Standby keeps replicating.
    // 2. Cleanly stops receiving Primary updates, flushes maintenance & checkpoint, and releases
    //    Standby's local Journal LOCK_EX file lock so an Engine / ShardedEngine / DirectInitiator
    //    can immediately take over the journal with uninterrupted sequences and ResendRequest history.
    [[nodiscard]] Result<StandbyPromotionResult> promote(
        std::function<Status()> pre_promote_fence = {}) noexcept;

    void stop() noexcept;

    [[nodiscard]] StandbyReplicationStatus status() const noexcept;

private:
    struct Impl;
    explicit JournalReplicationStandby(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_{};
};

} // namespace nimblefix::ha
