#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nimblefix/engine.hpp>

namespace nimblefix {

struct ShardedEngineConfig {
    EngineConfig base{};
    // Number of independent IoBackend reactor shards. 0 = auto (hardware_concurrency, clamped to [1, 64]).
    std::size_t shard_count{0};
    // Optional per-shard CPU core affinity list (e.g., {0, 1, 2, 3}). Empty disables core pinning;
    // if shorter than shard_count, remaining shards stay unpinned.
    std::vector<int> cpu_cores{};
    // Optional dedicated Accept/TLS/Logon handshake isolation shard. When true, listeners bind and
    // run TCP accept(), IP/CIDR filtering, TLS handshakes, and initial Logon routing on an isolated
    // shard thread so reconnect storms never introduce jitter onto steady-state trading shards 0..K-1.
    bool isolate_handshakes{false};
    // Optional Linux CPU core pinning for the dedicated handshake isolation shard (-1 = unpinned).
    int handshake_cpu_core{-1};
};

// Multi-core Sharded Reactor FIX Engine.
// Runs K completely independent IoBackend reactor loops (epoll / busy_poll / io_uring) with
// static session-to-shard pinning, preserving strict single-writer lock-free SessionCore and
// segmented mmap Journal ownership within every shard.
//
// Shared Acceptor listeners bind once on Shard 0; incoming TCP/TLS connections perform Logon
// routing on Shard 0 and hand off the accepted socket directly to the owning shard's reactor
// thread so 100% of steady-state order processing runs lock-free on that shard's pinned CPU core.
template <class Schema = FlatSchema, class Policy = Inline>
class ShardedEngine {
    static_assert(std::is_same_v<Schema, FlatSchema> || requires {
        { Schema::descriptor() } -> std::same_as<const SchemaDescriptor&>;
        { Schema::find_message(std::string_view{}) } -> std::same_as<const MessageDescriptor*>;
        { Schema::wire_hints() } -> std::same_as<WireHints>;
    }, "typed ShardedEngine Schema must expose descriptor(), find_message(), and wire_hints()");
    static_assert(std::is_same_v<Policy, Inline> || std::is_same_v<Policy, Queued>,
        "ShardedEngine Policy must be nimblefix::Inline or nimblefix::Queued");

public:
    static constexpr std::size_t auto_shard = std::numeric_limits<std::size_t>::max();
    static constexpr std::size_t max_shards = 64;

    ShardedEngine(const ShardedEngine&) = delete;
    ShardedEngine& operator=(const ShardedEngine&) = delete;
    ShardedEngine(ShardedEngine&&) noexcept = default;
    ShardedEngine& operator=(ShardedEngine&&) noexcept = default;

    [[nodiscard]] static Result<ShardedEngine> create(ShardedEngineConfig config) noexcept {
        try {
            std::size_t count = config.shard_count;
            if (count == 0) {
                const unsigned hw = std::thread::hardware_concurrency();
                count = hw == 0 ? 1U : std::min<std::size_t>(hw, max_shards);
            }
            if (count == 0 || count > max_shards) return Status{ErrorCode::invalid_config};
            if (config.cpu_cores.size() > max_shards) return Status{ErrorCode::invalid_config};
            if (config.isolate_handshakes && config.base.io_backend.kind == IoBackendKind::tcpdirect) {
                return Status{ErrorCode::unsupported};
            }

            const SchemaDescriptor* descriptor = nullptr;
            WireHints schema_wire_hints{};
            if constexpr (!std::is_same_v<Schema, FlatSchema>) {
                descriptor = &Schema::descriptor();
                schema_wire_hints = Schema::wire_hints();
            }

            std::shared_ptr<TelemetryWriter> shared_tel = config.base.shared_telemetry;
            if (!shared_tel && !config.base.telemetry_path.empty()) {
                const std::size_t cap = std::min<std::size_t>(1024, std::max<std::size_t>(64, config.base.max_sessions * count));
                auto created_tel = TelemetryWriter::create(config.base.telemetry_path, cap);
                if (!created_tel.ok()) return created_tel.status();
                shared_tel = std::move(created_tel).value();
            }

            std::unique_ptr<detail::EngineRuntime> handshake_shard{};
            if (config.isolate_handshakes) {
                EngineConfig hs_cfg = config.base;
                hs_cfg.shared_telemetry = shared_tel;
                hs_cfg.telemetry_path.clear();
                hs_cfg.cpu_core = config.handshake_cpu_core;
                auto created_hs = detail::EngineRuntime::create(std::move(hs_cfg),
                    std::is_same_v<Policy, Queued>, descriptor, schema_wire_hints);
                if (!created_hs.ok()) return created_hs.status();
                handshake_shard = std::move(created_hs).value();
            }

            std::vector<std::unique_ptr<detail::EngineRuntime>> shards;
            shards.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                EngineConfig shard_cfg = config.base;
                shard_cfg.shared_telemetry = shared_tel;
                shard_cfg.telemetry_path.clear();
                if (i < config.cpu_cores.size()) {
                    shard_cfg.cpu_core = config.cpu_cores[i];
                } else {
                    shard_cfg.cpu_core = -1;
                }
                auto created = detail::EngineRuntime::create(std::move(shard_cfg),
                    std::is_same_v<Policy, Queued>, descriptor, schema_wire_hints);
                if (!created.ok()) return created.status();
                shards.push_back(std::move(created).value());
            }
            return ShardedEngine{std::move(shards), std::move(handshake_shard)};
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    [[nodiscard]] std::size_t shard_count() const noexcept { return shards_.size(); }
    [[nodiscard]] bool has_isolated_handshake_shard() const noexcept { return handshake_shard_ != nullptr; }

    [[nodiscard]] std::size_t session_shard(std::string_view session_name) const noexcept {
        if (!map_mutex_) return auto_shard;
        std::lock_guard lock(*map_mutex_);
        const auto it = sessions_.find(std::string{session_name});
        return it == sessions_.end() ? auto_shard : it->second.shard;
    }

    // Callback registrations are replicated across all shards. Individual sessions are strictly
    // single-threaded on their pinned shard; shared state touched across different sessions must
    // be synchronized or thread_local.
    template <class Callback>
        requires std::is_same_v<Schema, FlatSchema> &&
            std::is_invocable_r_v<Status, Callback&, SessionContext&, const FlatMessageView&>
    [[nodiscard]] Status on_message(Callback&& callback) noexcept {
        try {
            if (!detail::callback_is_present(callback)) return {ErrorCode::invalid_config};
            auto fn = std::forward<Callback>(callback);
            for (auto& shard : shards_) {
                const auto st = shard->on_message(
                    [cb = fn](SessionContext& ctx, const FlatMessageView& msg, const DeliveryInfo&) mutable {
                        return std::invoke(cb, ctx, msg);
                    });
                if (!st.ok()) return st;
            }
            return Status::success();
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    template <class Callback>
        requires std::is_same_v<Schema, FlatSchema> &&
            std::is_invocable_r_v<Status, Callback&, SessionContext&,
                const FlatMessageView&, const DeliveryInfo&>
    [[nodiscard]] Status on_message(Callback&& callback) noexcept {
        try {
            if (!detail::callback_is_present(callback)) return {ErrorCode::invalid_config};
            auto fn = std::forward<Callback>(callback);
            for (auto& shard : shards_) {
                const auto st = shard->on_message(fn);
                if (!st.ok()) return st;
            }
            return Status::success();
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    template <class Message, class Callback>
        requires (!std::is_same_v<Schema, FlatSchema>) &&
            requires { typename Message::schema_type; typename Message::view_type; } &&
            std::is_same_v<Schema, typename Message::schema_type> &&
            (std::is_invocable_r_v<Status, Callback&, SessionContext&, typename Message::view_type> ||
             std::is_invocable_r_v<Status, Callback&, SessionContext&, const typename Message::view_type&> ||
             std::is_invocable_r_v<Status, Callback&, SessionContext&,
                typename Message::view_type, const DeliveryInfo&> ||
             std::is_invocable_r_v<Status, Callback&, SessionContext&,
                const typename Message::view_type&, const DeliveryInfo&>)
    [[nodiscard]] Status on(Callback&& callback) noexcept {
        try {
            if (!detail::callback_is_present(callback)) return {ErrorCode::invalid_config};
            if (Schema::find_message(Message::msg_type) == nullptr)
                return {ErrorCode::schema_mismatch, tag::msg_type};
            using View = typename Message::view_type;
            auto fn = std::forward<Callback>(callback);
            for (auto& shard : shards_) {
                const auto st = shard->on_typed_message(Message::msg_type,
                    [cb = fn](SessionContext& ctx, const FlatMessageView& flat,
                              const DeliveryInfo& info) mutable -> Status {
                        View view{flat};
                        if constexpr (std::is_invocable_r_v<Status, Callback&,
                                          SessionContext&, View, const DeliveryInfo&>)
                            return std::invoke(cb, ctx, std::move(view), info);
                        else if constexpr (std::is_invocable_r_v<Status, Callback&,
                                               SessionContext&, const View&, const DeliveryInfo&>)
                            return std::invoke(cb, ctx, std::as_const(view), info);
                        else if constexpr (std::is_invocable_r_v<Status, Callback&, SessionContext&, View>)
                            return std::invoke(cb, ctx, std::move(view));
                        else
                            return std::invoke(cb, ctx, std::as_const(view));
                    });
                if (!st.ok()) return st;
            }
            return Status::success();
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    template <class Message>
        requires (!std::is_same_v<Schema, FlatSchema>) &&
            requires { typename Message::schema_type; } &&
            std::is_same_v<Schema, typename Message::schema_type>
    [[nodiscard]] Status ignore(std::string_view reason) noexcept {
        if (Schema::find_message(Message::msg_type) == nullptr)
            return {ErrorCode::schema_mismatch, tag::msg_type};
        for (auto& shard : shards_) {
            if (const auto st = shard->ignore_message(Message::msg_type, reason); !st.ok()) return st;
        }
        return Status::success();
    }

    [[nodiscard]] Status ignore_message(std::string_view msg_type,
        std::string_view reason) noexcept requires std::is_same_v<Schema, FlatSchema> {
        for (auto& shard : shards_) {
            if (const auto st = shard->ignore_message(msg_type, reason); !st.ok()) return st;
        }
        return Status::success();
    }

    template <class Callback>
        requires std::is_invocable_r_v<Status, Callback&, SessionContext&>
    [[nodiscard]] Status on_session_active(Callback&& callback) noexcept {
        try {
            if (!detail::callback_is_present(callback)) return {ErrorCode::invalid_config};
            auto fn = std::forward<Callback>(callback);
            for (auto& shard : shards_) {
                if (const auto st = shard->on_session_active(fn); !st.ok()) return st;
            }
            return Status::success();
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    template <class Callback>
        requires std::is_invocable_r_v<void, Callback&, const ErrorEvent&>
    [[nodiscard]] Status on_error(Callback&& callback) noexcept {
        try {
            if (!detail::callback_is_present(callback)) return {ErrorCode::invalid_config};
            auto fn = std::forward<Callback>(callback);
            if (handshake_shard_) {
                if (const auto st = handshake_shard_->on_error(fn); !st.ok()) return st;
            }
            for (auto& shard : shards_) {
                if (const auto st = shard->on_error(fn); !st.ok()) return st;
            }
            return Status::success();
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    // Bind a shared listening socket on the handshake isolation shard (when enabled) or Shard 0,
    // and register handoff listeners on all remaining trading shards.
    [[nodiscard]] Result<ListenerHandle> add_listener(ListenerConfig config) noexcept {
        if (shards_.empty()) return Status{ErrorCode::invalid_config};
        try {
            if (handshake_shard_) {
                auto primary = handshake_shard_->add_listener(config);
                if (!primary.ok()) return primary.status();
                for (std::size_t i = 0; i < shards_.size(); ++i) {
                    const auto handoff = shards_[i]->add_handoff_listener(config);
                    if (!handoff.ok()) return handoff.status();
                }
                return primary;
            }
            auto primary = shards_[0]->add_listener(config);
            if (!primary.ok()) return primary.status();
            for (std::size_t i = 1; i < shards_.size(); ++i) {
                const auto handoff = shards_[i]->add_handoff_listener(config);
                if (!handoff.ok()) return handoff.status();
            }
            return primary;
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    // Safe both before run() and dynamically at runtime without restarting shards.
    [[nodiscard]] Result<SessionHandle> add_initiator(InitiatorConfig config,
        std::size_t shard_index = auto_shard) noexcept {
        if (shards_.empty() || !map_mutex_ || !lifecycle_mutex_) return Status{ErrorCode::invalid_config};
        // Structural additions cannot run synchronously from inside an Inline reactor callback
        // (nor wait on lifecycle_mutex_ held by an external thread awaiting this shard).
        if (in_any_inline_callback()) return Status{ErrorCode::not_ready};
        try {
            std::lock_guard lifecycle_lock(*lifecycle_mutex_);
            wait_shards_ready_if_running();
            std::size_t target = shard_index;
            const std::string name = config.name;
            {
                std::lock_guard lock(*map_mutex_);
                if (sessions_.contains(name)) return Status{ErrorCode::invalid_config};
                if (target == auto_shard) target = next_rr_shard_++ % shards_.size();
            }
            if (target >= shards_.size()) return Status{ErrorCode::invalid_config};
            auto handle = shards_[target]->add_initiator(std::move(config));
            if (!handle.ok()) return handle.status();
            {
                std::lock_guard lock(*map_mutex_);
                const auto [it, inserted] =
                    sessions_.emplace(name, SessionMeta{target, false, {}, FixVersion::fix44, {}, {}});
                if (!inserted) {
                    (void)shards_[target]->remove_session(name);
                    return Status{ErrorCode::invalid_config};
                }
            }
            return handle;
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    // Safe both before run() and dynamically at runtime without restarting shards.
    [[nodiscard]] Result<SessionHandle> add_acceptor(AcceptorConfig config,
        std::size_t shard_index = auto_shard) noexcept {
        if (shards_.empty() || !map_mutex_ || !lifecycle_mutex_) return Status{ErrorCode::invalid_config};
        if (in_any_inline_callback()) return Status{ErrorCode::not_ready};
        try {
            std::lock_guard lifecycle_lock(*lifecycle_mutex_);
            wait_shards_ready_if_running();
            std::size_t target = shard_index;
            const std::string name = config.name;
            {
                std::lock_guard lock(*map_mutex_);
                if (sessions_.contains(name)) return Status{ErrorCode::invalid_config};
                if (target == auto_shard) target = next_rr_shard_++ % shards_.size();
            }
            if (target >= shards_.size()) return Status{ErrorCode::invalid_config};
            const std::string listener_name = config.listener;
            const FixVersion version = config.settings.version;
            const std::string local_comp = config.local_comp_id;
            const std::string remote_comp = config.remote_comp_id;
            const bool verify_checksum = config.settings.verify_checksum;
            const WireHints route_wire_hints = config.settings.schema_wire_hints;
            auto handle = shards_[target]->add_acceptor(std::move(config));
            if (!handle.ok()) return handle.status();
            const bool needs_remote_route = (handshake_shard_ != nullptr) || (target != 0);
            if (needs_remote_route) {
                auto& owner = handshake_shard_ ? *handshake_shard_ : *shards_[0];
                const auto routed = owner.register_remote_acceptor_route(
                    listener_name, version, local_comp, remote_comp, shards_[target].get(),
                    verify_checksum, route_wire_hints);
                if (!routed.ok()) {
                    (void)shards_[target]->remove_session(name);
                    return routed;
                }
            }
            {
                std::lock_guard lock(*map_mutex_);
                const auto [it, inserted] = sessions_.emplace(
                    name, SessionMeta{target, true, listener_name, version, local_comp, remote_comp});
                if (!inserted) {
                    if (needs_remote_route) {
                        auto& owner = handshake_shard_ ? *handshake_shard_ : *shards_[0];
                        (void)owner.unregister_remote_acceptor_route(
                            listener_name, version, local_comp, remote_comp);
                    }
                    (void)shards_[target]->remove_session(name);
                    return Status{ErrorCode::invalid_config};
                }
            }
            return handle;
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    // Dynamically remove an initiator or acceptor session (before run() or at runtime).
    // Lock order invariant (strictly acyclic):
    //   external callers: lifecycle_mutex_ -> map_mutex_ -> shard admin queue/cv
    //   Inline callbacks: NEVER acquire lifecycle_mutex_ and NEVER block on any shard cv;
    //                     under leaf map_mutex_ they enqueue non-blocking async/deferred
    //                     removal and route unregistration in FIFO order before erasing.
    [[nodiscard]] Status remove_session(std::string_view session_name) noexcept {
        if (shards_.empty() || !map_mutex_ || !lifecycle_mutex_) return Status{ErrorCode::invalid_config};
        try {
            if (in_any_inline_callback()) {
                std::lock_guard lock(*map_mutex_);
                const auto it = sessions_.find(std::string{session_name});
                if (it == sessions_.end()) return Status{ErrorCode::invalid_value};
                const SessionMeta meta = it->second;
                if (meta.shard >= shards_.size()) return Status{ErrorCode::invalid_value};
                const auto st = shards_[meta.shard]->remove_session_async(session_name);
                if (!st.ok()) return st;
                if (meta.is_acceptor && (handshake_shard_ != nullptr || meta.shard != 0)) {
                    auto& owner = handshake_shard_ ? *handshake_shard_ : *shards_[0];
                    (void)owner.unregister_remote_acceptor_route_async(
                        meta.listener, meta.version, meta.local_comp_id, meta.remote_comp_id);
                }
                sessions_.erase(it);
                return Status::success();
            }
            std::lock_guard lifecycle_lock(*lifecycle_mutex_);
            wait_shards_ready_if_running();
            SessionMeta meta{};
            {
                std::lock_guard lock(*map_mutex_);
                const auto it = sessions_.find(std::string{session_name});
                if (it == sessions_.end()) return Status{ErrorCode::invalid_value};
                meta = it->second;
            }
            if (meta.shard >= shards_.size()) return Status{ErrorCode::invalid_value};
            if (meta.is_acceptor && (handshake_shard_ != nullptr || meta.shard != 0)) {
                auto& owner = handshake_shard_ ? *handshake_shard_ : *shards_[0];
                (void)owner.unregister_remote_acceptor_route(
                    meta.listener, meta.version, meta.local_comp_id, meta.remote_comp_id);
            }
            const auto st = shards_[meta.shard]->remove_session(session_name);
            if (st.ok()) {
                std::lock_guard lock(*map_mutex_);
                sessions_.erase(std::string{session_name});
            }
            return st;
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    [[nodiscard]] Status activate_session(std::string_view session_name) noexcept {
        const std::size_t shard = session_shard(session_name);
        if (shard == auto_shard || shard >= shards_.size()) return Status{ErrorCode::invalid_value};
        if (in_any_inline_callback()) return shards_[shard]->activate_session_async(session_name);
        return shards_[shard]->activate_session(session_name);
    }

    [[nodiscard]] Status deactivate_session(std::string_view session_name,
        std::string_view reason = {}) noexcept {
        const std::size_t shard = session_shard(session_name);
        if (shard == auto_shard || shard >= shards_.size()) return Status{ErrorCode::invalid_value};
        if (in_any_inline_callback()) return shards_[shard]->deactivate_session_async(session_name, reason);
        return shards_[shard]->deactivate_session(session_name, reason);
    }

    [[nodiscard]] Status validate() const noexcept {
        if (handshake_shard_) {
            if (const auto st = handshake_shard_->validate(); !st.ok()) return st;
        }
        for (const auto& shard : shards_) {
            if (const auto st = shard->validate(); !st.ok()) return st;
        }
        return Status::success();
    }

    // Runs Shards 1..K-1 (plus optional isolated handshake shard) on dedicated OS threads
    // and runs Shard 0 on the calling thread until request_stop() or a fatal shard error.
    [[nodiscard]] Status run() noexcept {
        if (shards_.empty() || !in_run_ || !run_finished_ || !started_shards_)
            return Status{ErrorCode::invalid_config};
        try {
            const std::size_t k = shards_.size();
            const bool has_hs = (handshake_shard_ != nullptr);
            const std::size_t total = k + (has_hs ? 1U : 0U);
            started_shards_->store(0, std::memory_order_release);
            run_finished_->store(false, std::memory_order_release);
            in_run_->store(true, std::memory_order_release);

            std::vector<Status> results(total, Status::success());
            std::vector<std::thread> workers;
            workers.reserve((k > 0 ? k - 1 : 0) + (has_hs ? 1U : 0U));

            const auto run_one = [this](detail::EngineRuntime& rt) noexcept -> Status {
                const auto st = rt.start();
                started_shards_->fetch_add(1, std::memory_order_release);
                if (!st.ok()) return st;
                while (rt.running()) {
                    const auto polled = rt.poll_once(1000);
                    if (!polled.ok()) return polled;
                }
                return Status::success();
            };

            if (has_hs) {
                workers.emplace_back([this, k, &results, &run_one] {
                    results[k] = run_one(*handshake_shard_);
                    if (!results[k].ok()) request_stop();
                });
            }
            for (std::size_t i = 1; i < k; ++i) {
                workers.emplace_back([this, i, &results, &run_one] {
                    results[i] = run_one(*shards_[i]);
                    if (!results[i].ok()) request_stop();
                });
            }
            results[0] = run_one(*shards_[0]);
            if (!results[0].ok()) request_stop();
            for (auto& t : workers) {
                if (t.joinable()) t.join();
            }
            run_finished_->store(true, std::memory_order_release);
            for (const auto& st : results) {
                if (!st.ok()) return st;
            }
            return Status::success();
        } catch (...) {
            request_stop();
            run_finished_->store(true, std::memory_order_release);
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    void request_stop() noexcept {
        if (handshake_shard_) handshake_shard_->request_stop();
        for (auto& shard : shards_) {
            if (shard) shard->request_stop();
        }
    }

    [[nodiscard]] bool running() const noexcept {
        const std::size_t total = shards_.size() + (handshake_shard_ ? 1U : 0U);
        if (total == 0 || !started_shards_ ||
            started_shards_->load(std::memory_order_acquire) < total) {
            return false;
        }
        if (handshake_shard_ && handshake_shard_->running()) return true;
        for (const auto& shard : shards_) {
            if (shard && shard->running()) return true;
        }
        return false;
    }

    [[nodiscard]] Result<SessionSnapshot> snapshot(std::string_view name) const noexcept {
        const std::size_t shard = session_shard(name);
        if (shard == auto_shard || shard >= shards_.size()) return Status{ErrorCode::invalid_value};
        return shards_[shard]->snapshot(name);
    }

    [[nodiscard]] Status request_logout(std::string_view session_name,
        std::string_view reason = {}) noexcept {
        const std::size_t shard = session_shard(session_name);
        if (shard == auto_shard || shard >= shards_.size()) return Status{ErrorCode::invalid_value};
        return shards_[shard]->request_logout(session_name, reason);
    }

    [[nodiscard]] Status request_reconnect(std::string_view session_name) noexcept {
        const std::size_t shard = session_shard(session_name);
        if (shard == auto_shard || shard >= shards_.size()) return Status{ErrorCode::invalid_value};
        return shards_[shard]->request_reconnect(session_name);
    }

    [[nodiscard]] Status request_sequence_reset(std::string_view session_name,
        std::string_view reason = "admin sequence reset") noexcept {
        const std::size_t shard = session_shard(session_name);
        if (shard == auto_shard || shard >= shards_.size()) return Status{ErrorCode::invalid_value};
        if (in_any_inline_callback()) return shards_[shard]->request_sequence_reset_async(session_name, reason);
        return shards_[shard]->request_sequence_reset(session_name, reason);
    }

    [[nodiscard]] Status adjust_sequences(std::string_view session_name,
        std::uint64_t next_inbound, std::uint64_t next_outbound,
        std::string_view reason = "admin sequence adjust") noexcept {
        if (in_any_inline_callback()) return Status{ErrorCode::not_ready};
        const std::size_t shard = session_shard(session_name);
        if (shard == auto_shard || shard >= shards_.size()) return Status{ErrorCode::invalid_value};
        return shards_[shard]->adjust_sequences(session_name, next_inbound, next_outbound, reason);
    }

    [[nodiscard]] Result<TcpEndpoint> listener_endpoint(std::string_view name) const noexcept {
        if (shards_.empty()) return Status{ErrorCode::invalid_value};
        return (handshake_shard_ ? handshake_shard_ : shards_[0])->listener_endpoint(name);
    }

    [[nodiscard]] std::uint64_t dropped_diagnostics() const noexcept {
        std::uint64_t total = handshake_shard_ ? handshake_shard_->dropped_diagnostics() : 0;
        for (const auto& shard : shards_) {
            if (shard) total += shard->dropped_diagnostics();
        }
        return total;
    }

private:
    struct SessionMeta {
        std::size_t shard{};
        bool is_acceptor{};
        std::string listener;
        FixVersion version{FixVersion::fix44};
        std::string local_comp_id;
        std::string remote_comp_id;
    };

    [[nodiscard]] bool in_any_inline_callback() const noexcept {
        if (handshake_shard_ && handshake_shard_->in_inline_callback()) return true;
        for (const auto& shard : shards_) {
            if (shard && shard->in_inline_callback()) return true;
        }
        return false;
    }

    void wait_shards_ready_if_running() const noexcept {
        if (!in_run_ || !started_shards_ || !run_finished_) return;
        if (!in_run_->load(std::memory_order_acquire)) return;
        const std::size_t total = shards_.size() + (handshake_shard_ ? 1U : 0U);
        while (started_shards_->load(std::memory_order_acquire) < total &&
               !run_finished_->load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    ShardedEngine(std::vector<std::unique_ptr<detail::EngineRuntime>> shards,
                  std::unique_ptr<detail::EngineRuntime> handshake_shard) noexcept
        : shards_(std::move(shards)),
          handshake_shard_(std::move(handshake_shard)),
          map_mutex_(std::make_unique<std::mutex>()),
          lifecycle_mutex_(std::make_unique<std::mutex>()),
          started_shards_(std::make_unique<std::atomic<std::size_t>>(0)),
          in_run_(std::make_unique<std::atomic<bool>>(false)),
          run_finished_(std::make_unique<std::atomic<bool>>(false)) {}

    std::vector<std::unique_ptr<detail::EngineRuntime>> shards_{};
    std::unique_ptr<detail::EngineRuntime> handshake_shard_{};
    mutable std::unique_ptr<std::mutex> map_mutex_{};
    mutable std::unique_ptr<std::mutex> lifecycle_mutex_{};
    std::unique_ptr<std::atomic<std::size_t>> started_shards_{};
    std::unique_ptr<std::atomic<bool>> in_run_{};
    std::unique_ptr<std::atomic<bool>> run_finished_{};
    std::unordered_map<std::string, SessionMeta> sessions_{};
    std::size_t next_rr_shard_{0};
};

} // namespace nimblefix
