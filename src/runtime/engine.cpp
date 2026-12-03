#include "engine_internal.hpp"

namespace nimblefix::detail {

EngineRuntime::Impl::Impl(EngineConfig value, bool use_queued,
    const SchemaDescriptor* message_schema, WireHints schema_hints) : config(std::move(value)), field_scratch((config.max_frame_bytes / 4) + 16),
      queued(use_queued), schema(message_schema),
      life(std::make_shared<std::atomic<EngineLife>>(EngineLife::configured)) {
    const auto custom_hints = config.wire_hints.length_data_pairs;
    wire_hint_pairs.reserve(custom_hints.size() + schema_hints.length_data_pairs.size());
    wire_hint_pairs.insert(wire_hint_pairs.end(), custom_hints.begin(), custom_hints.end());
    for (const auto& pair : schema_hints.length_data_pairs) {
        const bool exists = std::any_of(wire_hint_pairs.begin(), wire_hint_pairs.end(),
            [&pair](const LengthDataPair& item) {
                return item.length_tag == pair.length_tag && item.data_tag == pair.data_tag;
            });
        if (!exists) wire_hint_pairs.push_back(pair);
    }
    if (const auto pv = prevalidate_wire_hints(wire_hint_pairs); pv.ok()) {
        wire_hints = pv.value();
    } else {
        wire_hints = WireHints{wire_hint_pairs};
    }
    wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    auto created_backend = create_io_backend(config.io_backend);
    if (!created_backend.ok()) {
        io_backend_status = created_backend.status();
        if (wake_fd >= 0) { ::close(wake_fd); wake_fd = -1; }
    } else if (wake_fd >= 0) {
        io_backend = std::move(created_backend).value();
        try {
            wake_control = std::make_shared<WakeControl>(wake_fd);
        } catch (...) {
            ::close(wake_fd);
            wake_fd = -1;
            io_backend.reset();
            throw;
        }
        wake_tag = make_tag(TargetKind::wake);
        io_sync_wake(wake_tag, wake_fd);
    } else {
        io_backend.reset();
    }
}
EngineRuntime::Impl::~Impl() {
    fail_pending_admin_commands(Status{ErrorCode::engine_stopped});
    stop_workers();
    discard_stopped_worker_state();
    stop_diagnostics();
    close_all();
    for (auto& session : sessions) if (session && session->sender) session->sender->mark_stopped();
    // Tear down io_uring / epoll before peer buffers or wake_fd are destroyed.
    io_backend.reset();
    if (wake_control) wake_control->close();
    wake_fd = -1;
}
std::chrono::system_clock::time_point EngineRuntime::Impl::current_schedule_time() const noexcept {
    return config.schedule_clock != nullptr ? config.schedule_clock() : std::chrono::system_clock::now();
}
void EngineRuntime::Impl::fail_pending_admin_commands(Status reason) noexcept {
    std::vector<AdminCommand> batch;
    {
        std::lock_guard lock(admin_mutex);
        batch.swap(admin_commands);
        has_admin_commands.store(false, std::memory_order_release);
    }
    for (auto& cmd : batch) {
        if (!cmd.reply) continue;
        {
            std::lock_guard rlock(cmd.reply->mutex);
            cmd.reply->status = reason;
            cmd.reply->done = true;
        }
        cmd.reply->cv.notify_all();
    }
}
void EngineRuntime::Impl::io_remove(IoTag& tag) noexcept {
    if (io_backend) io_backend->remove(tag);
}
void EngineRuntime::Impl::io_sync(IoTag& tag, int fd, std::uint32_t desired) noexcept {
    if (io_backend) io_backend->sync_readiness(tag, fd, desired);
}
void EngineRuntime::Impl::io_sync_wake(IoTag& tag, int fd) noexcept {
    if (io_backend) io_backend->sync_wake(tag, fd);
}
void EngineRuntime::Impl::cancel_peer_proactor(Peer& peer) noexcept {
    if (io_backend && io_backend->supports_proactor() &&
        (peer.uring_rx_in_flight || peer.uring_tx_in_flight) && peer.stream.valid()) {
        io_backend->cancel_tag(peer.io_tag, peer.stream.native_handle());
        io_backend->flush_submissions();
    }
    if (peer.driver) peer.driver->abort_staged_tx();
    peer.uring_tx_size = 0;
    peer.uring_tx_offset = 0;
    peer.uring_tx_submit_ns = 0;
    peer.uring_rx_eof_pending = false;
}
void EngineRuntime::Impl::close_pending(Pending& item) noexcept {
    const bool had_poll = item.io_tag.poll_armed;
    io_remove(item.io_tag);
    if (had_poll && io_backend && io_backend->supports_proactor()) {
        io_backend->flush_submissions();
    }
    item.closed = true;
    if (item.tls) {
        item.tls->close();
        item.tls.reset();
    }
    item.stream.close();
}
void EngineRuntime::Impl::close_all() noexcept {
    for (auto& session : sessions) if (session && session->sender) session->sender->set_active(false);
    for (auto& peer : peers) {
        if (peer->session && peer->driver) {
            peer->session->sender->sync_receipts(*peer->driver);
            if (!peer->session->sender->producer_lanes.empty())
                for (const auto& lane : peer->session->sender->producer_lanes)
                    if (lane) lane->sync_receipts(*peer->driver);
        }
        cancel_peer_proactor(*peer);
        io_remove(peer->io_tag);
        if (peer->tls) {
            peer->tls->close();
            peer->tls.reset();
        }
        peer->stream.close();
        peer->driver.reset();
    }
    for (auto& pending_peer : pending) {
        close_pending(*pending_peer);
    }
    for (auto& listener : listeners) {
        io_remove(listener.io_tag);
        if (listener.socket) listener.socket->close();
    }
    {
        std::lock_guard lock(handoff_mutex);
        incoming_handoffs.clear();
        has_pending_handoffs.store(false, std::memory_order_release);
    }
    io_remove(wake_tag);
}
Status EngineRuntime::Impl::validate_config() const noexcept {
    if (wake_fd < 0 || config.storage.directory.empty() ||
        config.heartbeat_ms == 0 || config.connect_timeout_ms == 0 ||
        config.reconnect_delay_ms == 0 || config.logon_timeout_ms == 0 ||
        config.write_stall_ms == 0 || config.logout_timeout_ms == 0 ||
        config.max_frame_bytes < 128 || config.max_frame_bytes > default_max_frame_bytes ||
        config.max_sessions == 0 || config.max_pending_connections == 0 ||
        config.max_pending_messages == 0 || config.max_pending_bytes == 0 ||
        config.max_pending_inbound_messages == 0 ||
        config.max_pending_sender_messages == 0 || config.max_pending_sender_bytes == 0 ||
        config.sender_receipt_capacity == 0 || config.diagnostic_capacity == 0 ||
        config.max_producer_lanes_per_session > 64 ||
        config.max_pending_sender_bytes > std::numeric_limits<std::size_t>::max() -
            (alignof(std::max_align_t) - 1))
        return {ErrorCode::invalid_config};
    if (config.max_pending_messages <= 8 ||
        config.max_frame_bytes > std::numeric_limits<std::size_t>::max() / 3 ||
        config.max_pending_bytes < config.max_frame_bytes * 3 ||
        config.max_pending_inbound_bytes < config.max_frame_bytes)
        return {ErrorCode::invalid_config};
    if (queued && (config.queued.worker_threads == 0 ||
        config.queued.max_pending_callbacks == 0 ||
        config.queued.max_pending_callback_bytes < config.max_frame_bytes))
        return {ErrorCode::invalid_config};
    for (std::size_t i = 0; i < wire_hint_pairs.size(); ++i) {
        const auto left = wire_hint_pairs[i];
        if (left.length_tag == 0 || left.data_tag == 0 || left.length_tag == left.data_tag)
            return {ErrorCode::invalid_config};
        for (std::size_t j = i + 1; j < wire_hint_pairs.size(); ++j) {
            const auto right = wire_hint_pairs[j];
            const bool conflict =
                (left.length_tag == right.length_tag && left.data_tag != right.data_tag) ||
                (left.data_tag == right.data_tag && left.length_tag != right.length_tag) ||
                (left.length_tag == right.data_tag && left.data_tag != right.length_tag) ||
                (left.data_tag == right.length_tag && left.length_tag != right.data_tag);
            if (conflict) return {ErrorCode::invalid_config};
        }
    }
    constexpr std::size_t journal_superblock_bytes = 4096;
    constexpr std::size_t journal_record_header_bytes = 64;
    if (config.storage.journal_capacity_bytes <
            journal_superblock_bytes + journal_record_header_bytes ||
        config.storage.journal_max_records == 0 ||
        config.storage.journal_max_records >
            (config.storage.journal_capacity_bytes - journal_superblock_bytes) /
                journal_record_header_bytes)
        return {ErrorCode::invalid_config};
    if (config.storage.segment_bytes != 0 &&
        (config.storage.segment_bytes < 8192 ||
         config.storage.segment_bytes > config.storage.journal_capacity_bytes))
        return {ErrorCode::invalid_config};
    auto check_session_wire_hints = [this](WireHints hints) noexcept -> Status {
        const auto pairs = hints.length_data_pairs;
        for (std::size_t i = 0; i < pairs.size(); ++i) {
            const auto left = pairs[i];
            if (left.length_tag == 0 || left.data_tag == 0 || left.length_tag == left.data_tag)
                return {ErrorCode::invalid_config};
            for (const auto& right : wire_hint_pairs) {
                const bool conflict =
                    (left.length_tag == right.length_tag && left.data_tag != right.data_tag) ||
                    (left.data_tag == right.data_tag && left.length_tag != right.length_tag) ||
                    (left.length_tag == right.data_tag && left.data_tag != right.length_tag) ||
                    (left.data_tag == right.length_tag && left.length_tag != right.data_tag);
                if (conflict) return {ErrorCode::invalid_config};
            }
        }
        return Status::success();
    };
    for (const auto& item : initiators) {
        const SchemaDescriptor* eff_schema = item.settings.schema != nullptr ? item.settings.schema : schema;
        if (eff_schema != nullptr) {
            if (eff_schema->messages.empty()) return {ErrorCode::schema_mismatch};
            if (!eff_schema->matches_session(item.settings.version, item.settings.default_appl_ver_id))
                return {ErrorCode::unsupported_protocol, tag::begin_string};
        }
        if (const auto hst = check_session_wire_hints(item.settings.schema_wire_hints); !hst.ok()) return hst;
        if (!item.socket_options.local_bind_ip.empty() &&
            !is_numeric_host(item.socket_options.local_bind_ip, true))
            return {ErrorCode::invalid_config};
        const auto status = validate_session_settings(item.settings, false, item.tls.enabled);
        if (!status.ok()) return status;
        if (item.settings.flow_control &&
            (item.settings.flow_control->max_pending_bytes < config.max_frame_bytes * 3 ||
             item.settings.flow_control->max_pending_inbound_bytes < config.max_frame_bytes))
            return {ErrorCode::invalid_config};
        if (item.tls.enabled) {
            const auto context = TlsContext::create(item.tls, false);
            if (!context.ok()) return context.status();
        }
    }
    for (const auto& item : listeners) {
        if (!item.config.socket_options.local_bind_ip.empty() &&
            !is_numeric_host(item.config.socket_options.local_bind_ip, true))
            return {ErrorCode::invalid_config};
        if (item.config.tls.enabled) {
            const auto context = TlsContext::create(item.config.tls, true);
            if (!context.ok()) return context.status();
        }
    }
    for (const auto& item : acceptors) {
        const SchemaDescriptor* eff_schema = item.config.settings.schema != nullptr
            ? item.config.settings.schema : schema;
        if (eff_schema != nullptr) {
            if (eff_schema->messages.empty()) return {ErrorCode::schema_mismatch};
            if (!eff_schema->matches_session(item.config.settings.version, item.config.settings.default_appl_ver_id))
                return {ErrorCode::unsupported_protocol, tag::begin_string};
        }
        if (const auto hst = check_session_wire_hints(item.config.settings.schema_wire_hints); !hst.ok()) return hst;
        if (item.listener_index >= listeners.size()) return {ErrorCode::invalid_config};
        const auto status = validate_session_settings(item.config.settings, true,
            listeners[item.listener_index].config.tls.enabled);
        if (!status.ok()) return status;
        if (item.config.settings.flow_control &&
            (item.config.settings.flow_control->max_pending_bytes < config.max_frame_bytes * 3 ||
             item.config.settings.flow_control->max_pending_inbound_bytes < config.max_frame_bytes))
            return {ErrorCode::invalid_config};
    }
    for (const auto& route : remote_routes) {
        if (route.listener_index >= listeners.size()) return {ErrorCode::invalid_config};
        if (const auto hst = check_session_wire_hints(WireHints{route.wire_hint_pairs}); !hst.ok()) return hst;
    }
    for (std::size_t li = 0; li < listeners.size(); ++li) {
        std::vector<LengthDataPair> listener_pairs = wire_hint_pairs;
        auto merge_listener_pairs = [&](std::span<const LengthDataPair> extra) -> Status {
            for (const auto& left : extra) {
                bool exists = false;
                for (const auto& right : listener_pairs) {
                    if (left.length_tag == right.length_tag && left.data_tag == right.data_tag) {
                        exists = true;
                        continue;
                    }
                    const bool conflict =
                        (left.length_tag == right.length_tag && left.data_tag != right.data_tag) ||
                        (left.data_tag == right.data_tag && left.length_tag != right.length_tag) ||
                        (left.length_tag == right.data_tag && left.data_tag != right.length_tag) ||
                        (left.data_tag == right.length_tag && left.length_tag != right.data_tag);
                    if (conflict) return {ErrorCode::invalid_config};
                }
                if (!exists) listener_pairs.push_back(left);
            }
            return Status::success();
        };
        for (const auto& acc : acceptors) {
            if (acc.listener_index != li) continue;
            if (const auto st = merge_listener_pairs(acc.config.settings.schema_wire_hints.length_data_pairs); !st.ok())
                return st;
        }
        for (const auto& route : remote_routes) {
            if (route.listener_index != li) continue;
            if (const auto st = merge_listener_pairs(route.wire_hint_pairs); !st.ok())
                return st;
        }
    }
    if (initiators.size() + acceptors.size() > config.max_sessions)
        return {ErrorCode::invalid_config};
    return Status::success();
}
void EngineRuntime::Impl::wake() noexcept {
    if (wake_control) wake_control->wake();
}
std::shared_ptr<SessionControl> EngineRuntime::Impl::make_session_control(
    std::string name, std::string local_comp, std::string remote_comp, const SessionSettings& settings) {
    auto control = std::make_shared<SessionControl>();
    control->name = name;
    control->verify_checksum = settings.verify_checksum;
    const auto session_hints = settings.schema_wire_hints.length_data_pairs;
    if (!session_hints.empty()) {
        control->wire_hint_pairs.reserve(wire_hint_pairs.size() + session_hints.size());
        control->wire_hint_pairs.insert(control->wire_hint_pairs.end(),
            wire_hint_pairs.begin(), wire_hint_pairs.end());
        for (const auto& pair : session_hints) {
            const bool exists = std::any_of(control->wire_hint_pairs.begin(), control->wire_hint_pairs.end(),
                [&pair](const LengthDataPair& item) {
                    return item.length_tag == pair.length_tag && item.data_tag == pair.data_tag;
                });
            if (!exists) control->wire_hint_pairs.push_back(pair);
        }
        if (const auto pv = prevalidate_wire_hints(control->wire_hint_pairs); pv.ok()) {
            control->wire_hints = pv.value();
        } else {
            control->wire_hints = WireHints{control->wire_hint_pairs};
        }
    }
    const auto max_pending_age_ms = settings.flow_control
        ? settings.flow_control->max_pending_age_ms : config.max_pending_age_ms;
    const SchemaDescriptor* eff_schema = settings.schema != nullptr ? settings.schema : schema;
    control->sender = std::make_shared<SenderSharedState>(name,
        std::move(local_comp), std::move(remote_comp),
        eff_schema == nullptr ? std::string{} : std::string{eff_schema->fingerprint},
        schema == nullptr,
        config.max_pending_sender_messages, config.max_pending_sender_bytes,
        config.sender_receipt_capacity, config.max_frame_bytes,
        config.max_producer_lanes_per_session, life, wake_control,
        settings.version, settings.emit_last_processed_seq, max_pending_age_ms);
    {
        std::lock_guard lock(sessions_mutex);
        sessions.push_back(control);
    }
    return control;
}
Status EngineRuntime::Impl::dispatch_business(SessionContext& context,
    const FlatMessageView& message, const DeliveryInfo& info) {
    std::string_view msg_type{};
    std::size_t msg_type_offset = 0;
    const auto fields = message.fields();
    if (fields.size() >= 3 && fields[2].tag == tag::msg_type) {
        msg_type = fields[2].value;
        msg_type_offset = fields[2].offset;
    } else {
        auto type_field = message.find_unique(tag::msg_type);
        if (!type_field.ok()) return type_field.status();
        msg_type = type_field.value().value;
        msg_type_offset = type_field.value().offset;
    }
    if (schema == nullptr) {
        const auto ignored_type = std::lower_bound(ignored_messages.begin(), ignored_messages.end(),
            msg_type, [](const IgnoredMessageType& item, std::string_view value) {
                return item.msg_type < value;
            });
        if (ignored_type != ignored_messages.end() &&
            ignored_type->msg_type == msg_type) return Status::success();
        if (!message_callback) return Status{ErrorCode::message_unhandled, tag::msg_type};
        return message_callback(context, message, info);
    }
    const auto* descriptor = schema->find_message(msg_type);
    if (descriptor == nullptr)
        return Status{ErrorCode::message_unhandled, tag::msg_type, msg_type_offset};
    const auto handler = std::lower_bound(typed_handlers.begin(), typed_handlers.end(),
        msg_type, [](const RegisteredMessageHandler& item, std::string_view value) {
            return item.msg_type < value;
        });
    if (handler != typed_handlers.end() && handler->msg_type == msg_type)
        return handler->callback(context, message, info);
    const auto ignored_type = std::lower_bound(ignored_messages.begin(), ignored_messages.end(),
        msg_type, [](const IgnoredMessageType& item, std::string_view value) {
            return item.msg_type < value;
        });
    if (ignored_type != ignored_messages.end() && ignored_type->msg_type == msg_type)
        return Status::success();
    return Status{ErrorCode::message_unhandled, tag::msg_type, msg_type_offset};
}
void EngineRuntime::Impl::publish_snapshots() noexcept {
    for (const auto& peer : peers) if (peer->session && peer->driver) {
        auto& session = *peer->session;
        const auto& driver = *peer->driver;
        session.next_inbound_seq.store(driver.next_inbound_seq(), std::memory_order_relaxed);
        session.next_outbound_seq.store(driver.next_outbound_seq(), std::memory_order_relaxed);
        session.pending_messages.store(driver.pending_messages(), std::memory_order_relaxed);
        session.pending_bytes.store(driver.pending_bytes(), std::memory_order_relaxed);
        session.pending_inbound_messages.store(driver.pending_inbound_messages(), std::memory_order_relaxed);
        session.pending_inbound_bytes.store(driver.pending_inbound_bytes(), std::memory_order_relaxed);
        session.read_paused.store(!driver.can_receive(), std::memory_order_relaxed);
        if (auto* slot = session.telemetry_slot;
            slot != nullptr && !session.removed.load(std::memory_order_acquire)) {
            const auto next_out = driver.next_outbound_seq();
            const auto out_frames = std::max<std::uint64_t>(
                session.outbound_frames.load(std::memory_order_relaxed),
                next_out > 1 ? next_out - 1 : 0ULL);
            slot->state.store(static_cast<std::uint8_t>(session.state.load(std::memory_order_relaxed)),
                              std::memory_order_relaxed);
            slot->generation.store(session.generation.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
            slot->next_inbound_seq.store(driver.next_inbound_seq(), std::memory_order_relaxed);
            slot->next_outbound_seq.store(next_out, std::memory_order_relaxed);
            slot->inbound_frames.store(session.received_frames.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
            slot->outbound_frames.store(out_frames, std::memory_order_relaxed);
            slot->business_deliveries.store(session.business_deliveries.load(std::memory_order_relaxed),
                                            std::memory_order_relaxed);
            slot->inbound_bytes.store(session.received_bytes.load(std::memory_order_relaxed),
                                      std::memory_order_relaxed);
            slot->outbound_bytes.store(session.written_bytes.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
            slot->active_endpoint_index.store(session.active_endpoint_index.load(std::memory_order_relaxed),
                                              std::memory_order_relaxed);
            slot->unexpected_fields.store(session.unexpected_fields.load(std::memory_order_relaxed),
                                          std::memory_order_relaxed);
            slot->last_update_ns.store(telemetry_now_ns(), std::memory_order_relaxed);
        }
    }
}
SessionConfig EngineRuntime::Impl::make_session_config(const Peer& peer, SessionRole role) const {
    const auto key = stable_session_key(peer.local_comp_id, peer.remote_comp_id, peer.settings);
    SessionConfig session;
    session.role = role;
    session.name = peer.name;
    session.storage_directory = config.storage.directory.string();
    session.session_key = key;
    session.local_comp_id = peer.local_comp_id;
    session.remote_comp_id = peer.remote_comp_id;
    session.heartbeat_ms = config.heartbeat_ms;
    session.logon_timeout_ms = config.logon_timeout_ms;
    session.write_stall_ms = config.write_stall_ms;
    session.logout_timeout_ms = config.logout_timeout_ms;
    session.max_pending_age_ms = config.max_pending_age_ms;
    session.max_frame_bytes = config.max_frame_bytes;
    session.max_pending_messages = config.max_pending_messages;
    session.max_pending_bytes = config.max_pending_bytes;
    session.admin_reserve_bytes = config.max_frame_bytes * 2;
    session.max_pending_inbound_messages = config.max_pending_inbound_messages;
    session.max_pending_inbound_bytes = config.max_pending_inbound_bytes;
    session.receipt_capacity = config.sender_receipt_capacity;
    session.journal_capacity_bytes = config.storage.journal_capacity_bytes;
    session.journal_max_records = config.storage.journal_max_records;
    session.journal_segment_bytes = config.storage.segment_bytes;
    session.journal_max_segments = config.storage.max_segments;
    session.retain_outbound_messages = config.storage.retain_outbound_messages;
    session.journal_async_maintenance = config.storage.async_maintenance;
    session.settings = peer.settings;
    session.tls_verified = peer.tls && peer.tls->handshake_complete();
    session.logon_preauthenticated = role == SessionRole::acceptor;
    if (peer.settings.flow_control) {
        const auto& flow = *peer.settings.flow_control;
        session.max_pending_messages = flow.max_pending_messages;
        session.max_pending_bytes = flow.max_pending_bytes;
        session.max_pending_inbound_messages = flow.max_pending_inbound_messages;
        session.max_pending_inbound_bytes = flow.max_pending_inbound_bytes;
        session.max_pending_age_ms = flow.max_pending_age_ms;
        session.write_stall_ms = flow.write_stall_ms;
    }
    return session;
}
Status EngineRuntime::Impl::open_driver(Peer& peer, SessionRole role) noexcept {
    try {
        peer.telemetry_probes = config.telemetry_stage_probes;
        peer.wire_hint_pairs.clear();
        const auto session_hints = peer.settings.schema_wire_hints.length_data_pairs;
        if (!session_hints.empty()) {
            peer.wire_hint_pairs.reserve(wire_hint_pairs.size() + session_hints.size());
            peer.wire_hint_pairs.insert(peer.wire_hint_pairs.end(), wire_hint_pairs.begin(), wire_hint_pairs.end());
            for (const auto& pair : session_hints) {
                const bool exists = std::any_of(peer.wire_hint_pairs.begin(), peer.wire_hint_pairs.end(),
                    [&pair](const LengthDataPair& item) {
                        return item.length_tag == pair.length_tag && item.data_tag == pair.data_tag;
                    });
                if (!exists) peer.wire_hint_pairs.push_back(pair);
            }
            if (const auto pv = prevalidate_wire_hints(peer.wire_hint_pairs); pv.ok()) {
                peer.wire_hints = pv.value();
            } else {
                peer.wire_hints = WireHints{peer.wire_hint_pairs};
            }
        } else {
            peer.wire_hints = WireHints{{}, true, true};
        }
        const SchemaDescriptor* effective_schema =
            peer.settings.schema != nullptr ? peer.settings.schema : schema;
        SessionCallbacks callbacks;
        callbacks.deferred_delivery = queued;
        {
            callbacks.validate_message = [this, peer_ptr = &peer, effective_schema](const FlatMessageView& message) {
                const std::uint64_t v_t0 = (peer_ptr->telemetry_probes && peer_ptr->session &&
                                            peer_ptr->session->telemetry_slot)
                    ? telemetry_now_ns() : 0ULL;
                auto finish = [&](Status st) noexcept -> Status {
                    if (v_t0 != 0ULL) {
                        peer_ptr->session->telemetry_slot->record_stage(
                            TelemetryStage::validate, telemetry_now_ns() - v_t0);
                    }
                    return st;
                };
                std::string_view msg_type{};
                std::size_t msg_type_offset = 0;
                if (effective_schema != nullptr) {
                    const auto fields = message.fields();
                    if (fields.size() >= 3 && fields[2].tag == tag::msg_type) {
                        msg_type = fields[2].value;
                        msg_type_offset = fields[2].offset;
                    } else {
                        const auto type = message.find_unique(tag::msg_type);
                        if (!type.ok()) return finish(type.status());
                        msg_type = type.value().value;
                        msg_type_offset = type.value().offset;
                    }
                    const auto policy = peer_ptr->settings.unexpected_field_policy;
                    std::uint64_t unexpected_count = 0;
                    const auto schema_status = validate_schema_message_for_type(
                        *effective_schema, msg_type, msg_type_offset, fields, ValidationLevel::strict,
                        message.parsed_index(), policy,
                        policy == UnexpectedFieldPolicy::ignore_with_metric ? &unexpected_count : nullptr,
                        message.ascii_verified());
                    if (!schema_status.ok()) return finish(schema_status);
                    if (unexpected_count != 0 && peer_ptr->session) {
                        peer_ptr->session->unexpected_fields.fetch_add(
                            unexpected_count, std::memory_order_relaxed);
                        if (peer_ptr->session->telemetry_slot != nullptr) {
                            peer_ptr->session->telemetry_slot->inc_unexpected_fields(unexpected_count);
                        }
                    }
                }
                if (config.message_validator) {
                    CallbackScope cb_guard(inline_callback_depth, this);
                    const auto checked = config.message_validator(message);
                    if (!checked.ok()) return finish(checked);
                }
                peer_ptr->last_validated_handler = nullptr;
                if (schema != nullptr) {
                    const auto h = std::lower_bound(typed_handlers.begin(), typed_handlers.end(),
                        msg_type, [](const RegisteredMessageHandler& item, std::string_view value) {
                            return item.msg_type < value;
                        });
                    const bool handled = h != typed_handlers.end() && h->msg_type == msg_type;
                    if (handled) {
                        peer_ptr->last_validated_handler = &*h;
                    } else {
                        const auto ig = std::lower_bound(ignored_messages.begin(), ignored_messages.end(),
                            msg_type, [](const IgnoredMessageType& item, std::string_view value) {
                                return item.msg_type < value;
                            });
                        const bool ignored = ig != ignored_messages.end() && ig->msg_type == msg_type;
                        if (!ignored) return finish(Status{ErrorCode::message_unhandled, tag::msg_type});
                    }
                }
                return finish(Status::success());
            };
        }
        callbacks.wire_hints = peer.effective_wire_hints(wire_hints);
        callbacks.deferred_active = queued && static_cast<bool>(active_callback);
        if (callbacks.deferred_active) {
            callbacks.on_deferred_active = [this, peer_ptr = &peer]() -> Status {
                if (!peer_ptr->session || !peer_ptr->driver)
                    return Status{ErrorCode::engine_stopped};
                auto& session = *peer_ptr->session;
                const auto generation = peer_ptr->generation;
                const auto deferred = peer_ptr->driver->defer_active();
                if (!deferred.ok()) return deferred;
                session.state.store(SessionState::active, std::memory_order_release);
                session.sender->set_active(true);
                session.active_callback_pending = true;
                session.active_pending_generation = generation;
                const auto scheduled = schedule_active_callback(peer_ptr->session, generation);
                if (scheduled.ok() || scheduled.code == ErrorCode::queue_full)
                    return Status::success();
                session.active_callback_pending = false;
                session.sender->set_active(false);
                return scheduled;
            };
        }
        if (queued) {
            callbacks.on_deferred_message = [this, peer_ptr = &peer](const DeliveryLease& lease) {
                if (!peer_ptr->session) return Status{ErrorCode::engine_stopped};
                const auto generation = peer_ptr->generation;
                peer_ptr->session->callback_record_id = lease.info.record_id;
                peer_ptr->session->callback_generation = generation;
                peer_ptr->session->callback_commands_processed = 0;
                peer_ptr->session->callback_replies_appended = 0;
                peer_ptr->session->callback_send_failure = Status::success();
                const auto queued_status = enqueue_delivery(lease, peer_ptr->session, generation);
                if (!queued_status.ok()) {
                    peer_ptr->session->callback_record_id = 0;
                    return queued_status;
                }
                peer_ptr->session->callback_started_ms = monotonic_ms();
                peer_ptr->deferred_delivery_id = lease.info.record_id;
                peer_ptr->dependent_reply_count = 0;
                peer_ptr->dependent_commands_processed = 0;
                peer_ptr->dependent_send_failure = Status::success();
                const auto deferred = peer_ptr->driver
                    ? peer_ptr->driver->defer_delivery(lease.info)
                    : Status{ErrorCode::engine_stopped};
                return deferred;
            };
        } else {
            callbacks.on_message = [this, peer_ptr = &peer](SessionContext& context,
                const FlatMessageView& message, const DeliveryInfo& info) -> Status {
                if (peer_ptr->session && peer_ptr->session->removed.load(std::memory_order_acquire))
                    return Status{ErrorCode::engine_stopped};
                Status delivered{};
                const auto* cached = peer_ptr->last_validated_handler;
                peer_ptr->last_validated_handler = nullptr;
                const auto fields = message.fields();
                {
                    CallbackScope cb_guard(inline_callback_depth, this);
                    if (cached != nullptr && fields.size() >= 3 && fields[2].tag == 35 &&
                        fields[2].value == cached->msg_type) {
                        delivered = cached->callback(context, message, info);
                    } else {
                        delivered = dispatch_business(context, message, info);
                    }
                }
                if (delivered.ok() && peer_ptr->session)
                    peer_ptr->session->business_deliveries.fetch_add(1, std::memory_order_relaxed);
                return delivered;
            };
        }
        callbacks.on_active = [this, peer_ptr = &peer](SessionContext& context) -> Status {
            if (peer_ptr->session) {
                if (peer_ptr->session->removed.load(std::memory_order_acquire)) return Status::success();
                if (peer_ptr->driver) {
                    peer_ptr->session->next_inbound_seq.store(
                        peer_ptr->driver->next_inbound_seq(), std::memory_order_relaxed);
                    peer_ptr->session->next_outbound_seq.store(
                        peer_ptr->driver->next_outbound_seq(), std::memory_order_relaxed);
                }
                peer_ptr->session->sender->set_active(true);
                peer_ptr->session->state.store(SessionState::active, std::memory_order_release);
            }
            if (!active_callback || queued) return Status::success();
            CallbackScope cb_guard(inline_callback_depth, this);
            return active_callback(context);
        };
        callbacks.on_error = [this, peer_ptr = &peer](Status status) {
            if (peer_ptr->session && peer_ptr->driver) {
                peer_ptr->session->state.store(peer_ptr->driver->state(), std::memory_order_release);
                if (status.code == ErrorCode::io_error && peer_ptr->driver->state() == SessionState::failed)
                    peer_ptr->disabled = true;
            }
            report_error(peer_ptr->name, status);
        };
        auto opened = SessionDriver::create(make_session_config(peer, role), std::move(callbacks));
        if (!opened.ok()) return opened.status();
        peer.driver.emplace(std::move(opened).value());
        if (peer.session) {
            peer.generation = peer.session->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
            peer.session->state.store(peer.driver->state(), std::memory_order_release);
            peer.session->sender->set_active(false);
        }
        return Status::success();
    } catch (...) {
        return {ErrorCode::capacity_exceeded};
    }
}
Status EngineRuntime::Impl::start_initiators() noexcept {
    try {
        peers.reserve(peers.size() + initiators.size());
        for (std::size_t i = 0; i < initiators.size(); ++i) {
            const auto& declaration = initiators[i];
            auto peer = std::make_unique<Peer>();
            peer->initiator = true;
            peer->name = declaration.name;
            peer->local_comp_id = declaration.sender_comp_id;
            peer->remote_comp_id = declaration.target_comp_id;
            peer->session = initiator_sessions[i];
            std::vector<TcpEndpoint> eps = declaration.endpoints;
            if (eps.empty()) eps.push_back(declaration.endpoint);
            peer->endpoint = eps.front();
            peer->failover.configure(std::move(eps), declaration.connection_strategy, config.reconnect_delay_ms);
            peer->socket_options = declaration.socket_options;
            peer->settings = declaration.settings;
            peer->last_schedule_window_id = peer->settings.schedule.window_id(current_schedule_time());
            if (peer->session && peer->session->prestart_admin_reset) {
                peer->pending_admin_reset = true;
                peer->pending_admin_reset_reason = peer->session->prestart_admin_reset_reason;
                peer->session->prestart_admin_reset = false;
                peer->session->prestart_admin_reset_reason.clear();
            }
            peer->tls_config = declaration.tls;
            if (declaration.tls.enabled) {
                auto context = TlsContext::create(declaration.tls, false);
                if (!context.ok()) return context.status();
                peer->tls_context = std::move(context).value();
            }
            peer->receive_buffer.reserve(config.max_frame_bytes + read_chunk_size);
            auto opened = open_driver(*peer, SessionRole::initiator);
            if (!opened.ok()) {
                report_error(peer->name, opened);
                peer->disabled = true;
                peer->session->state.store(SessionState::failed, std::memory_order_release);
            }
            peers.push_back(std::move(peer));
        }
        return Status::success();
    } catch (...) {
        return {ErrorCode::capacity_exceeded};
    }
}
Status EngineRuntime::Impl::bind_listeners() noexcept {
    try {
    for (auto& listener : listeners) {
        if (listener.handoff_only) continue;
        if (listener.config.tls.enabled) {
            auto context = TlsContext::create(listener.config.tls, true);
            if (!context.ok()) return context.status();
            listener.tls_context = std::move(context).value();
        }
        auto bound = ManagedListener::bind(io_backend.get(), listener.config.endpoint.host,
            listener.config.endpoint.port, static_cast<int>(listener.config.backlog),
            listener.config.socket_options);
        if (!bound.ok()) return bound.status();
        listener.socket.emplace(std::move(bound).value());
        auto endpoint = listener.socket->local_endpoint();
        if (!endpoint.ok()) return endpoint.status();
        {
            std::lock_guard lock(endpoint_mutex);
            listener.published = TcpEndpoint{endpoint.value().host, endpoint.value().port};
        }
    }
    return Status::success();
    } catch (...) {
        return {ErrorCode::capacity_exceeded};
    }
}
Status EngineRuntime::Impl::create_storage_directory() noexcept {
    try {
        std::error_code error;
        std::filesystem::create_directories(config.storage.directory, error);
        if (error) return {ErrorCode::io_error, 0, static_cast<std::size_t>(error.value())};
        return Status::success();
    } catch (...) {
        return {ErrorCode::io_error};
    }
}
Status EngineRuntime::Impl::begin_connect(Peer& peer, std::uint64_t now) noexcept {
    if (!peer.initiator || peer.connection != Connection::disconnected ||
        peer.closed || peer.disabled ||
        (peer.session && peer.session->deactivated.load(std::memory_order_acquire)) ||
        now < peer.reconnect_at) return Status::success();
    if (peer.failover.exhausted()) {
        peer.disabled = true;
        if (peer.session) peer.session->state.store(SessionState::failed, std::memory_order_release);
        return Status::success();
    }
    const auto now_sys = current_schedule_time();
    if (!peer.settings.schedule.contains(now_sys)) {
        peer.reconnect_at = now + 1000;
        return Status::success();
    }
    if (!peer.driver) {
        const auto opened = open_driver(peer, SessionRole::initiator);
        if (!opened.ok()) {
            report_error(peer.name, opened);
            peer.disabled = true;
            if (peer.session) peer.session->state.store(SessionState::failed, std::memory_order_release);
            return opened;
        }
        now = monotonic_ms();
    }
    if (peer.settings.schedule.reset_on_schedule_boundary) {
        const auto cur_win = peer.settings.schedule.window_id(now_sys);
        if (cur_win != 0) {
            if (peer.last_schedule_window_id != 0 && cur_win != peer.last_schedule_window_id) {
                const auto armed = peer.driver->arm_one_shot_sequence_reset("schedule boundary auto-reset");
                if (!armed.ok()) {
                    report_error(peer.name, armed);
                    peer.disabled = true;
                    if (peer.session) peer.session->state.store(SessionState::failed, std::memory_order_release);
                    return armed;
                }
            }
            peer.last_schedule_window_id = cur_win;
        }
    }
    if (peer.pending_admin_reset) {
        const std::string_view reason = peer.pending_admin_reset_reason.empty()
            ? std::string_view{"admin sequence reset"}
            : std::string_view{peer.pending_admin_reset_reason};
        const auto armed = peer.driver->arm_one_shot_sequence_reset(reason);
        peer.pending_admin_reset = false;
        peer.pending_admin_reset_reason.clear();
        if (!armed.ok()) {
            report_error(peer.name, armed);
            return armed;
        }
    }
    const std::size_t max_immediate = std::max<std::size_t>(1, peer.failover.size());
    Status last_error{ErrorCode::io_error};
    for (std::size_t attempt = 0; attempt < max_immediate; ++attempt) {
        peer.endpoint = peer.failover.current_endpoint();
        if (peer.session) {
            peer.session->active_endpoint_index.store(
                peer.failover.current_index(), std::memory_order_release);
        }
        bool in_progress = false;
        Result<ManagedStream> connected = Status{ErrorCode::io_error};
        if (io_backend && io_backend->uses_custom_transport()) {
            auto custom = io_backend->connect(peer.endpoint.host, peer.endpoint.port,
                in_progress, peer.socket_options);
            if (custom.ok()) {
                connected = ManagedStream{io_backend.get(), custom.value()};
            } else {
                connected = custom.status();
            }
        } else {
            auto posix = TcpStream::connect(peer.endpoint.host, peer.endpoint.port,
                in_progress, peer.socket_options);
            if (posix.ok()) {
                connected = ManagedStream{std::move(posix).value()};
            } else {
                connected = posix.status();
            }
        }
        if (connected.ok()) {
            peer.clear_receive();
            peer.stream = std::move(connected).value();
            peer.connection = in_progress ? Connection::connecting : Connection::connected;
            peer.connect_deadline = now + config.connect_timeout_ms;
            if (!in_progress) return connected_peer(peer, now);
            return Status::success();
        }
        last_error = connected.status();
        report_error(peer.name, last_error);
        (void)peer.failover.on_failure_or_disconnect(now, false);
        peer.reconnect_at = peer.failover.next_connect_at_ms();
        if (peer.failover.exhausted()) {
            peer.disabled = true;
            if (peer.session) peer.session->state.store(SessionState::failed, std::memory_order_release);
            return last_error;
        }
        if (peer.reconnect_at > now) {
            return last_error;
        }
    }
    return last_error;
}
Status EngineRuntime::Impl::connected_peer(Peer& peer, std::uint64_t now) noexcept {
    if (peer.tls_config.enabled && !peer.tls) {
        auto stream = TlsStream::create(peer.tls_context, peer.stream.native_handle(),
            peer.tls_config.server_name.empty() ? peer.endpoint.host : peer.tls_config.server_name);
        if (!stream.ok()) {
            drop_peer(peer, stream.status(), now, true);
            return stream.status();
        }
        peer.tls.emplace(std::move(stream).value());
        peer.handshake_deadline = now + peer.tls_config.handshake_timeout_ms;
    }
    if (peer.tls && !peer.tls->handshake_complete()) {
        peer.connection = Connection::handshaking;
        const auto progress = peer.tls->handshake();
        if (!progress.status.ok() || progress.peer_closed) {
            const auto failure = progress.status.ok() ? Status{ErrorCode::tls_error} : progress.status;
            drop_peer(peer, failure, now, true);
            return failure;
        }
        if (!peer.tls->handshake_complete()) return Status::success();
    }
    peer.connection = Connection::connected;
    peer.schedule_logout_sent = false;
    peer.read_pause_since = 0;
    const auto wall = wall_timestamp();
    const auto status = peer.driver
        ? peer.driver->connected(now, timestamp_view(wall, peer.settings.timestamp_precision))
        : Status{ErrorCode::invalid_config};
    if (!status.ok()) {
        drop_peer(peer, status, now, false);
        return status;
    }
    peer.driver_connected = true;
    if (peer.session) {
        const auto state = peer.driver->state();
        peer.session->state.store(state, std::memory_order_release);
        if (state != SessionState::active) peer.session->sender->set_active(false);
    }
    return Status::success();
}
bool EngineRuntime::Impl::peer_waiting_graceful_callback(const Peer& peer) noexcept {
    return peer.driver && peer.driver->state() == SessionState::closed &&
        peer.driver->should_close() && peer.session &&
        peer.session->callback_in_flight.load(std::memory_order_acquire);
}
void EngineRuntime::Impl::detach_closed_transport(Peer& peer) noexcept {
    cancel_peer_proactor(peer);
    io_remove(peer.io_tag);
    if (peer.tls) {
        peer.tls->close();
        peer.tls.reset();
    }
    peer.stream.close();
    peer.clear_receive();
    if (peer.session) peer.session->sender->set_active(false);
}
void EngineRuntime::Impl::drop_peer(Peer& peer, Status reason, std::uint64_t now,
               bool report) noexcept {
    const bool graceful_eof = reason.code == ErrorCode::connection_closed &&
        peer.driver && peer.driver->state() == SessionState::closed;
    if (shutdown_started && !reason.ok() && reason.code != ErrorCode::engine_stopped &&
        !graceful_eof) {
        if (shutdown_status.ok()) shutdown_status = reason;
        // A raw EOF before the Logout acknowledgement has no driver
        // error notification. Transport write errors already notified.
        if (reason.code == ErrorCode::connection_closed && peer.driver &&
            peer.driver->status().ok()) report = true;
    }
    cancel_peer_proactor(peer);
    io_remove(peer.io_tag);
    if (peer.tls) {
        if (graceful_eof || shutdown_started ||
            (peer.driver && peer.driver->state() == SessionState::closed)) {
            peer.tls->close();
        }
        peer.tls.reset();
    }
    peer.stream.close();
    if (peer.session) peer.session->sender->set_active(false);
    const bool was_connected = peer.connection == Connection::connected;
    peer.connection = Connection::disconnected;
    peer.clear_receive();
    if (was_connected && peer.driver && peer.driver_connected) {
        const auto disconnected = peer.driver->disconnected(
            Status{ErrorCode::connection_closed}, now);
        if (!disconnected.ok() && report) report_error(peer.name, disconnected);
    }
    if (peer.session) peer.session->state.store(peer.driver
        ? peer.driver->state() : SessionState::disconnected, std::memory_order_release);
    peer.driver_connected = false;
    peer.deferred_delivery_id = 0;
    peer.dependent_reply_count = 0;
    peer.dependent_commands_processed = 0;
    peer.dependent_send_failure = Status::success();
    if (peer.session && peer.driver) {
        peer.session->sender->sync_receipts(*peer.driver);
        if (!peer.session->sender->producer_lanes.empty())
            for (const auto& lane : peer.session->sender->producer_lanes)
                if (lane) lane->sync_receipts(*peer.driver);
    }
    // Reopen the journal from its committed sequence state on reconnect.
    // This also discards a failed driver after a protocol/callback error.
    peer.driver.reset();
    if (report) report_error(peer.name, reason);
    const bool session_fatal = reason.code == ErrorCode::corrupt_store || reason.code == ErrorCode::storage_full ||
        reason.code == ErrorCode::callback_failed || reason.code == ErrorCode::certificate_error ||
        reason.code == ErrorCode::authentication_failed || reason.code == ErrorCode::schema_mismatch ||
        reason.code == ErrorCode::history_unavailable || reason.code == ErrorCode::sequence_reset_denied;
    if ((session_fatal || peer.disabled) && peer.session) {
        peer.disabled = true;
        peer.session->state.store(SessionState::failed, std::memory_order_release);
    }
    if (peer.initiator) {
        if (!peer.disabled) {
            (void)peer.failover.on_failure_or_disconnect(now, peer.reached_active);
            peer.reached_active = false;
            peer.reconnect_at = peer.failover.next_connect_at_ms();
            if (peer.failover.exhausted()) {
                peer.disabled = true;
                if (peer.session) peer.session->state.store(SessionState::failed, std::memory_order_release);
            }
        } else {
            peer.reached_active = false;
            peer.reconnect_at = now + config.reconnect_delay_ms;
        }
    } else {
        peer.closed = true;
        if (peer.acceptor_index < acceptors.size()) {
            auto& acc = acceptors[peer.acceptor_index];
            if (acc.active == &peer) acc.active = nullptr;
            if (acc.pending_offline_reset) {
                const std::string reason = acc.pending_offline_reset_reason.empty()
                    ? std::string{"admin sequence reset"} : acc.pending_offline_reset_reason;
                acc.pending_offline_reset = false;
                acc.pending_offline_reset_reason.clear();
                const auto rst = apply_offline_acceptor_reset(acc, reason);
                if (!rst.ok()) report_error(acc.config.name, rst);
            }
        }
    }
}
bool EngineRuntime::Impl::parse_cidr_rule(std::string_view text, CidrRule& out) noexcept {
    if (text.empty() || text.size() > 64 || text.find('\0') != std::string_view::npos) return false;
    const std::size_t slash = text.find('/');
    const std::string_view ip_part = slash == std::string_view::npos ? text : text.substr(0, slash);
    if (ip_part.empty() || ip_part.size() >= INET6_ADDRSTRLEN) return false;
    std::array<char, INET6_ADDRSTRLEN> ip_buf{};
    std::memcpy(ip_buf.data(), ip_part.data(), ip_part.size());

    out = CidrRule{};
    std::uint8_t max_bits = 0;
    if (::inet_pton(AF_INET, ip_buf.data(), out.network.data()) == 1) {
        out.family = AF_INET;
        max_bits = 32;
    } else if (::inet_pton(AF_INET6, ip_buf.data(), out.network.data()) == 1) {
        out.family = AF_INET6;
        max_bits = 128;
    } else {
        return false;
    }

    std::uint8_t prefix = max_bits;
    if (slash != std::string_view::npos) {
        const std::string_view pfx_part = text.substr(slash + 1);
        if (pfx_part.empty() || pfx_part.size() > 3) return false;
        unsigned val = 0;
        for (const char ch : pfx_part) {
            if (ch < '0' || ch > '9') return false;
            val = val * 10U + static_cast<unsigned>(ch - '0');
        }
        if (val > max_bits) return false;
        prefix = static_cast<std::uint8_t>(val);
    }
    out.prefix_len = prefix;

    // Zero host bits beyond prefix_len so matching is pure masked equality.
    const std::size_t addr_bytes = max_bits / 8U;
    const std::size_t full_bytes = prefix / 8U;
    const std::uint8_t rem_bits = static_cast<std::uint8_t>(prefix % 8U);
    if (full_bytes < addr_bytes) {
        if (rem_bits != 0) {
            const std::uint8_t mask = static_cast<std::uint8_t>(0xFFU << (8U - rem_bits));
            out.network[full_bytes] &= mask;
            for (std::size_t i = full_bytes + 1; i < addr_bytes; ++i) out.network[i] = 0;
        } else {
            for (std::size_t i = full_bytes; i < addr_bytes; ++i) out.network[i] = 0;
        }
    }
    return true;
}
Status EngineRuntime::Impl::compile_accept_filter(const AcceptFilterConfig& cfg,
                                                  AcceptFilterState& out) noexcept {
    try {
        out = AcceptFilterState{};
        if (cfg.ip_allowlist.size() > 1024) return Status{ErrorCode::invalid_config};
        out.allowlist.reserve(cfg.ip_allowlist.size());
        for (const auto& entry : cfg.ip_allowlist) {
            CidrRule rule{};
            if (!parse_cidr_rule(entry, rule)) return Status{ErrorCode::invalid_config};
            out.allowlist.push_back(rule);
        }
        return Status::success();
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}
bool EngineRuntime::Impl::is_ipv4_mapped_v6(const std::array<std::uint8_t, 16>& b) noexcept {
    for (std::size_t i = 0; i < 10; ++i) if (b[i] != 0) return false;
    return b[10] == 0xFFU && b[11] == 0xFFU;
}
bool EngineRuntime::Impl::matches_cidr(const PeerAddress& peer, const CidrRule& rule) noexcept {
    const std::uint8_t* addr_ptr = nullptr;
    std::size_t addr_bytes = 0;
    if (rule.family == AF_INET) {
        if (peer.family == AF_INET) {
            addr_ptr = peer.bytes.data();
            addr_bytes = 4;
        } else if (peer.family == AF_INET6 && is_ipv4_mapped_v6(peer.bytes)) {
            addr_ptr = peer.bytes.data() + 12;
            addr_bytes = 4;
        } else {
            return false;
        }
    } else if (rule.family == AF_INET6 && peer.family == AF_INET6) {
        addr_ptr = peer.bytes.data();
        addr_bytes = 16;
    } else {
        return false;
    }
    const std::size_t full_bytes = rule.prefix_len / 8U;
    const std::uint8_t rem_bits = static_cast<std::uint8_t>(rule.prefix_len % 8U);
    for (std::size_t i = 0; i < full_bytes && i < addr_bytes; ++i) {
        if (addr_ptr[i] != rule.network[i]) return false;
    }
    if (rem_bits != 0 && full_bytes < addr_bytes) {
        const std::uint8_t mask = static_cast<std::uint8_t>(0xFFU << (8U - rem_bits));
        if ((addr_ptr[full_bytes] & mask) != rule.network[full_bytes]) return false;
    }
    return true;
}
Status EngineRuntime::Impl::evaluate_accept_filter(Listener& listener,
                                                   const PeerAddress& peer,
                                                   std::uint64_t now) noexcept {
    const auto& cfg = listener.config.accept_filter;
    auto& st = listener.filter;
    // 1. Pre-parsed IP/CIDR allowlist check (zero alloc, ~ns bitmask match).
    if (!st.allowlist.empty()) {
        bool allowed = false;
        for (const auto& rule : st.allowlist) {
            if (matches_cidr(peer, rule)) {
                allowed = true;
                break;
            }
        }
        if (!allowed) return Status{ErrorCode::access_denied};
    }
    // 2. Global listener connection rate limit.
    if (cfg.max_connections_per_sec != 0 &&
        !st.global_bucket.try_consume(cfg.max_connections_per_sec, cfg.burst_size, now)) {
        return Status{ErrorCode::rate_limited};
    }
    // 3. Per-source-IP connection rate limit (bounded table prevents spoofed-IP OOM).
    if (cfg.per_ip_max_connections_per_sec != 0 && peer.family != 0) {
        std::uint8_t norm_family = peer.family;
        std::array<std::uint8_t, 16> norm_addr{};
        if (peer.family == AF_INET) {
            std::memcpy(norm_addr.data(), peer.bytes.data(), 4);
        } else if (peer.family == AF_INET6 && is_ipv4_mapped_v6(peer.bytes)) {
            norm_family = AF_INET;
            std::memcpy(norm_addr.data(), peer.bytes.data() + 12, 4);
        } else {
            norm_addr = peer.bytes;
        }
        PerIpBucketEntry* entry = nullptr;
        std::size_t oldest_idx = 0;
        std::uint64_t oldest_ms = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t i = 0; i < st.per_ip_buckets.size(); ++i) {
            auto& b = st.per_ip_buckets[i];
            if (b.family == norm_family && b.addr == norm_addr) {
                entry = &b;
                break;
            }
            if (b.bucket.last_ms < oldest_ms) {
                oldest_ms = b.bucket.last_ms;
                oldest_idx = i;
            }
        }
        if (entry == nullptr) {
            try {
                if (st.per_ip_buckets.size() < AcceptFilterState::kMaxPerIpBuckets) {
                    st.per_ip_buckets.push_back(PerIpBucketEntry{norm_family, norm_addr, {}});
                    entry = &st.per_ip_buckets.back();
                } else {
                    st.per_ip_buckets[oldest_idx] = PerIpBucketEntry{norm_family, norm_addr, {}};
                    entry = &st.per_ip_buckets[oldest_idx];
                }
            } catch (...) {
                return Status{ErrorCode::rate_limited};
            }
        }
        if (!entry->bucket.try_consume(cfg.per_ip_max_connections_per_sec,
                                       cfg.per_ip_burst_size, now)) {
            return Status{ErrorCode::rate_limited};
        }
    }
    // 4. Optional custom user filter hook before TLS handshake or buffer allocation.
    if (cfg.custom_filter) {
        char ip_text[INET6_ADDRSTRLEN]{};
        if (peer.family == AF_INET) {
            (void)::inet_ntop(AF_INET, peer.bytes.data(), ip_text, sizeof(ip_text));
        } else if (peer.family == AF_INET6) {
            if (is_ipv4_mapped_v6(peer.bytes)) {
                (void)::inet_ntop(AF_INET, peer.bytes.data() + 12, ip_text, sizeof(ip_text));
            } else {
                (void)::inet_ntop(AF_INET6, peer.bytes.data(), ip_text, sizeof(ip_text));
            }
        }
        try {
            const Status custom_st = cfg.custom_filter(std::string_view{ip_text}, peer.port);
            if (!custom_st.ok()) return custom_st;
        } catch (...) {
            return Status{ErrorCode::access_denied};
        }
    }
    return Status::success();
}
Status EngineRuntime::Impl::start_accepts(Listener& listener, std::size_t listener_index,
                                  std::uint64_t now) noexcept {
    if (listener.accept_backoff_until != 0 && now < listener.accept_backoff_until)
        return Status::success();
    listener.accept_backoff_until = 0;
    for (std::size_t count = 0; count < 16; ++count) {
        PeerAddress peer_addr{};
        auto accepted = listener.socket->accept(&peer_addr);
        if (!accepted.ok()) {
            if (accepted.status().code == ErrorCode::need_more) return Status::success();
            if (accepted.status().code == ErrorCode::io_error &&
                (accepted.status().offset == EMFILE || accepted.status().offset == ENFILE)) {
                // Back off briefly under fd exhaustion instead of spinning 100% CPU.
                listener.accept_backoff_until = now + 50;
            }
            report_error(listener.config.name, accepted.status());
            return accepted.status();
        }
        // Apply IP/CIDR allowlist, rate limits, and custom accept filter BEFORE
        // pending slot consumption, TLS handshake, or receive buffer allocation.
        Status admitted{};
        {
            CallbackScope cb_guard(inline_callback_depth, this);
            admitted = evaluate_accept_filter(listener, peer_addr, now);
        }
        if (!admitted.ok()) {
            report_error(listener.config.name, admitted);
            continue; // RAII accepted stream closes immediately here.
        }
        if (pending.size() >= config.max_pending_connections)
            continue; // The RAII accepted stream closes here.
        try {
            auto connection = std::make_unique<Pending>();
            connection->listener_index = listener_index;
            connection->stream = std::move(accepted).value();
            connection->deadline = now + config.logon_timeout_ms;
            if (listener.config.tls.enabled) {
                auto stream = TlsStream::create(listener.tls_context, connection->stream.native_handle());
                if (!stream.ok()) { report_error({}, stream.status()); continue; }
                connection->tls.emplace(std::move(stream).value());
                connection->handshaking = true;
                connection->deadline = now + listener.config.tls.handshake_timeout_ms;
            }
            connection->receive_buffer.reserve(config.max_frame_bytes + read_chunk_size);
            pending.push_back(std::move(connection));
        } catch (...) {
            return {ErrorCode::capacity_exceeded};
        }
    }
    return Status::success();
}
std::size_t EngineRuntime::Impl::match_acceptor(std::size_t listener_index,
    std::string_view sender, std::string_view target, FixVersion version) const noexcept {
    for (std::size_t i = 0; i < acceptors.size(); ++i) {
        const auto& acceptor = acceptors[i];
        if (acceptor.listener_index == listener_index &&
            acceptor.config.settings.version == version &&
            acceptor.config.remote_comp_id == sender &&
            acceptor.config.local_comp_id == target) return i;
    }
    return no_index;
}
void EngineRuntime::Impl::pending_framing_policy(std::size_t listener_index,
    std::vector<LengthDataPair>& out_pairs, bool& out_verify_checksum) const {
    out_pairs = wire_hint_pairs;
    out_verify_checksum = true;
    auto append_unique = [&out_pairs](std::span<const LengthDataPair> extra) {
        for (const auto& candidate : extra) {
            bool found = false;
            for (const auto& existing : out_pairs) {
                if (existing.length_tag == candidate.length_tag &&
                    existing.data_tag == candidate.data_tag) {
                    found = true;
                    break;
                }
            }
            if (!found) out_pairs.push_back(candidate);
        }
    };
    for (const auto& acceptor : acceptors) {
        if (acceptor.listener_index != listener_index) continue;
        if (!acceptor.config.settings.verify_checksum) out_verify_checksum = false;
        append_unique(acceptor.config.settings.schema_wire_hints.length_data_pairs);
    }
    for (const auto& route : remote_routes) {
        if (route.listener_index != listener_index) continue;
        if (!route.verify_checksum) out_verify_checksum = false;
        append_unique(route.wire_hint_pairs);
    }
}
Status EngineRuntime::Impl::adopt_pending(Pending& source, FrameView first_frame,
                                   std::uint64_t now) noexcept {
    Status frame_status{};
    std::string error_name;
    bool identity_rejected = false;
    bool driver_registered = false;
    try {
    const std::string first_wire{first_frame.bytes};
    std::vector<LengthDataPair> pending_pairs;
    bool pending_verify_checksum = true;
    pending_framing_policy(source.listener_index, pending_pairs, pending_verify_checksum);
    const WireHints pending_hints{pending_pairs};
    frame_status = [&]() -> Status {
        const auto scratch_size = field_scratch.size();
        FlatMessageView message;
        auto status = parse_flat(first_frame,
            std::span<FieldView>{field_scratch.data(), scratch_size}, message,
            pending_hints, CodecLimits{config.max_frame_bytes, pending_verify_checksum});
        if (!status.ok()) return status;
        std::string_view type, sender, target;
        if (!(status = field_value(message, tag::msg_type, type)).ok() ||
            !(status = field_value(message, tag::sender_comp_id, sender)).ok() ||
            !(status = field_value(message, tag::target_comp_id, target)).ok()) return status;
        if (type != msg_type::logon) return {ErrorCode::protocol_error, tag::msg_type};
        const auto acceptor_index = match_acceptor(source.listener_index, sender, target, first_frame.version);
        if (acceptor_index == no_index) {
            for (const auto& route : remote_routes) {
                if (route.listener_index == source.listener_index &&
                    route.version == first_frame.version &&
                    route.remote_comp_id == sender &&
                    route.local_comp_id == target &&
                    route.target != nullptr && route.target->impl_ != nullptr) {
                    if (route.verify_checksum && !pending_verify_checksum) {
                        const WireHints route_hints = route.wire_hint_pairs.empty()
                            ? wire_hints : WireHints{route.wire_hint_pairs};
                        FrameView verified{};
                        if (const auto cs = inspect_frame(first_frame.bytes, verified, route_hints,
                                CodecLimits{config.max_frame_bytes, true}); !cs.ok())
                            return cs;
                    }
                    const bool had_poll = source.io_tag.poll_armed;
                    io_remove(source.io_tag);
                    if (had_poll && io_backend && io_backend->supports_proactor()) {
                        io_backend->flush_submissions();
                    }
                    HandoffItem item{};
                    item.listener_name = listeners[source.listener_index].config.name;
                    item.stream = std::move(source.stream);
                    item.tls = std::move(source.tls);
                    source.tls.reset();
                    item.receive_buffer = std::move(source.receive_buffer);
                    source.closed = true;
                    route.target->impl_->enqueue_handoff(std::move(item));
                    return Status::success();
                }
            }
            identity_rejected = true;
            return {ErrorCode::protocol_error, tag::sender_comp_id};
        }
        auto& acceptor = acceptors[acceptor_index];
        error_name = acceptor.config.name;
        if (acceptor.config.settings.verify_checksum && !pending_verify_checksum) {
            const WireHints acc_hints = acceptor.config.settings.schema_wire_hints.length_data_pairs.empty()
                ? wire_hints : acceptor.config.settings.schema_wire_hints;
            FrameView verified{};
            if (const auto cs = inspect_frame(first_frame.bytes, verified, acc_hints,
                    CodecLimits{config.max_frame_bytes, true}); !cs.ok())
                return cs;
        }
        const auto now_sys = current_schedule_time();
        if (!acceptor.config.settings.schedule.contains(now_sys))
            return {ErrorCode::schedule_closed};
        const auto authenticated = authenticate_logon(acceptor.config.settings.authentication,
            message, source.tls && source.tls->handshake_complete());
        if (!authenticated.ok()) return authenticated;
        if (acceptor.session->deactivated.load(std::memory_order_acquire))
            return {ErrorCode::not_ready};
        if (acceptor.session->state.load(std::memory_order_acquire) == SessionState::failed)
            return {ErrorCode::not_ready};
        if (acceptor.active != nullptr && !acceptor.active->closed) {
            identity_rejected = true;
            return {ErrorCode::protocol_error, tag::sender_comp_id};
        }
        std::string_view reset_flag_val{};
        const bool peer_sent_141_y =
            field_value(message, tag::reset_seq_num_flag, reset_flag_val).ok() && reset_flag_val == "Y";

        auto peer = std::make_unique<Peer>();
        peer->name = acceptor.config.name;
        peer->local_comp_id = acceptor.config.local_comp_id;
        peer->remote_comp_id = acceptor.config.remote_comp_id;
        peer->session = acceptor.session;
        peer->acceptor_index = acceptor_index;
        peer->settings = acceptor.config.settings;
        peer->tls = std::move(source.tls);
        io_remove(source.io_tag);
        peer->stream = std::move(source.stream);
        peer->receive_buffer = std::move(source.receive_buffer);
        peer->receive_head = first_frame.consumed;
        if (peer->receive_head >= peer->receive_buffer.size()) {
            peer->receive_buffer.clear();
            peer->receive_head = 0;
        }
        peer->receive_buffer.reserve(config.max_frame_bytes + read_chunk_size);
        auto opened = open_driver(*peer, SessionRole::acceptor);
        if (!opened.ok()) return opened;
        const auto cur_win = acceptor.config.settings.schedule.window_id(now_sys);
        bool need_offline_reset = acceptor.pending_offline_reset ||
            (acceptor.session && acceptor.session->prestart_admin_reset);
        std::string offline_reset_reason = acceptor.pending_offline_reset
            ? acceptor.pending_offline_reset_reason
            : (acceptor.session ? acceptor.session->prestart_admin_reset_reason : std::string{});
        if (acceptor.config.settings.schedule.reset_on_schedule_boundary &&
            cur_win != 0 && acceptor.last_schedule_window_id != 0 &&
            cur_win != acceptor.last_schedule_window_id) {
            need_offline_reset = true;
            if (offline_reset_reason.empty()) offline_reset_reason = "schedule boundary auto-reset";
        }
        if (need_offline_reset && !peer_sent_141_y) {
            const std::string_view r = offline_reset_reason.empty()
                ? std::string_view{"admin sequence reset"}
                : std::string_view{offline_reset_reason};
            const auto rst = peer->driver->reset_epoch_offline(r);
            if (!rst.ok()) return rst;
        }
        acceptor.pending_offline_reset = false;
        acceptor.pending_offline_reset_reason.clear();
        if (acceptor.session) {
            acceptor.session->prestart_admin_reset = false;
            acceptor.session->prestart_admin_reset_reason.clear();
        }
        if (cur_win != 0) acceptor.last_schedule_window_id = cur_win;
        peer->last_schedule_window_id = cur_win;
        now = monotonic_ms();
        peers.push_back(std::move(peer));
        auto& stored = *peers.back();
        driver_registered = true;
        acceptor.active = &stored;
        const auto connected_status = connected_peer(stored, now);
        if (!connected_status.ok()) return connected_status;
        const auto wall = wall_timestamp();
        const auto received = stored.driver->receive(first_wire, now,
            timestamp_view(wall, stored.settings.timestamp_precision));
        if (!received.ok()) {
            drop_peer(stored, received, now, false);
            return received;
        }
        if (stored.session && stored.session->removed.load(std::memory_order_acquire)) {
            return Status::success();
        }
        const auto processed = process_peer_buffer(stored, now);
        if (!processed.ok() || stored.closed) return processed;
        if (stored.session && stored.session->removed.load(std::memory_order_acquire)) {
            return Status::success();
        }
        if (stored.driver && stored.driver->needs_write()) {
            (void)write_peer(stored, now);
        }
        return Status::success();
    }();
    } catch (...) {
        frame_status = {ErrorCode::capacity_exceeded};
    }
    close_pending(source);
    if (!frame_status.ok()) {
        // A rejected connection is isolated. Unknown identities do not
        // acquire a driver, journal, or sequence state.
        if (!identity_rejected && !driver_registered)
            report_error(error_name, frame_status);
    }
    return frame_status;
}
Status EngineRuntime::Impl::process_peer_buffer(Peer& peer, std::uint64_t now,
    bool* hit_budget) noexcept {
    std::size_t processed = 0;
    if (hit_budget != nullptr) *hit_budget = false;
    while (!peer.closed && peer.connection == Connection::connected &&
           !(peer.session && peer.session->removed.load(std::memory_order_acquire)) &&
           peer.unread_size() != 0 && processed < frame_budget && peer.driver->can_receive()) {
        FrameView frame{};
        const bool probe = peer.telemetry_probes && peer.session && peer.session->telemetry_slot;
        const std::uint64_t p_t0 = probe ? telemetry_now_ns() : 0ULL;
        const auto status = inspect_frame(peer.unread_view(), frame, peer.effective_wire_hints(wire_hints),
            CodecLimits{config.max_frame_bytes, peer.settings.verify_checksum});
        if (status.code == ErrorCode::need_more) return Status::success();
        if (!status.ok()) {
            drop_peer(peer, status, now, true);
            return status;
        }
        const auto wall = wall_timestamp();
        const auto received = peer.driver->receive_verified(frame, now,
            timestamp_view(wall, peer.settings.timestamp_precision));
        if (p_t0 != 0ULL && received.code != ErrorCode::queue_full) {
            peer.session->telemetry_slot->record_stage(
                TelemetryStage::parse, telemetry_now_ns() - p_t0);
        }
        if (received.code == ErrorCode::queue_full) return Status::success();
        if (peer.session) {
            peer.session->received_frames.fetch_add(1, std::memory_order_relaxed);
            peer.session->received_bytes.fetch_add(frame.consumed, std::memory_order_relaxed);
        }
        peer.consume_receive(frame.consumed);
        ++processed;
        if (!received.ok()) {
            drop_peer(peer, received, now, false);
            return received;
        }
        if (peer.session) {
            const auto state = peer.driver->state();
            peer.session->state.store(state, std::memory_order_release);
            if (state == SessionState::active && peer.initiator && !peer.reached_active) {
                peer.reached_active = true;
                peer.failover.on_session_active();
            }
            if (state != SessionState::active) peer.session->sender->set_active(false);
        }
    }
    if (hit_budget != nullptr && processed == frame_budget && peer.unread_size() != 0) {
        *hit_budget = true;
    }
    return Status::success();
}
bool EngineRuntime::Impl::has_complete_buffered_frame(Peer& peer) noexcept {
    if (peer.closed || peer.connection != Connection::connected ||
        peer.unread_size() == 0 || !peer.driver || !peer.driver->can_receive()) return false;
    FrameView frame{};
    return inspect_frame(peer.unread_view(), frame, peer.effective_wire_hints(wire_hints),
        CodecLimits{config.max_frame_bytes, peer.settings.verify_checksum}).ok();
}
Status EngineRuntime::Impl::process_pending_buffer(Pending& connection,
                                           std::uint64_t now) noexcept {
    FrameView frame{};
    std::vector<LengthDataPair> pending_pairs;
    bool pending_verify_checksum = true;
    try {
        pending_framing_policy(connection.listener_index, pending_pairs, pending_verify_checksum);
    } catch (...) {
        close_pending(connection);
        report_error({}, Status{ErrorCode::capacity_exceeded});
        return {ErrorCode::capacity_exceeded};
    }
    const auto status = inspect_frame(connection.receive_buffer, frame, WireHints{pending_pairs},
        CodecLimits{config.max_frame_bytes, pending_verify_checksum});
    if (status.code == ErrorCode::need_more) return Status::success();
    if (!status.ok()) {
        close_pending(connection);
        report_error({}, status);
        return status;
    }
    return adopt_pending(connection, frame, now);
}
Status EngineRuntime::Impl::read_peer(Peer& peer, std::uint64_t now) noexcept {
    if (!peer.stream.valid()) return Status::success();
    char scratch[read_chunk_size];
    std::size_t total = 0;
    while (!peer.closed && peer.driver && peer.driver->can_receive() && total < io_byte_budget) {
        if (peer.unread_size() != 0) {
            bool hit_budget = false;
            const auto already_buffered = process_peer_buffer(peer, now, &hit_budget);
            if (!already_buffered.ok() || peer.closed) return already_buffered;
            if (!peer.driver->can_receive()) break;
            if (hit_budget && has_complete_buffered_frame(peer)) break;
            if (peer.unread_size() >= config.max_frame_bytes) {
                drop_peer(peer, Status{ErrorCode::too_large}, now, true);
                return {ErrorCode::too_large};
            }
        }
        const auto high_water = config.max_frame_bytes + read_chunk_size;
        if (peer.receive_buffer.size() >= high_water) peer.compact_receive();
        const auto available = high_water - peer.unread_size();
        const auto budget = io_byte_budget - total;
        const auto read_size = std::min({read_chunk_size, available, budget});
        if (read_size == 0) break;
        const std::uint64_t r_t0 = (peer.telemetry_probes && peer.session && peer.session->telemetry_slot)
            ? telemetry_now_ns() : 0ULL;
        const auto io = peer.tls ? peer.tls->read(std::span<char>{scratch, read_size})
            : peer.stream.read(std::span<char>{scratch, read_size});
        if (peer.tls && io.bytes != 0) peer.stream.rearm_quickack();
        if (r_t0 != 0ULL && io.bytes != 0) {
            peer.session->telemetry_slot->record_stage(TelemetryStage::read, telemetry_now_ns() - r_t0);
        }
        if (!io.status.ok()) {
            drop_peer(peer, io.status, now, true);
            return io.status;
        }
        if (io.peer_closed) {
            if (peer_waiting_graceful_callback(peer)) {
                detach_closed_transport(peer);
                return Status::success();
            }
            drop_peer(peer, Status{ErrorCode::connection_closed}, now, false);
            return Status::success();
        }
        if (io.would_block) break;
        if (io.bytes == 0) break;
        total += io.bytes;
        try {
            peer.receive_buffer.append(scratch, io.bytes);
        } catch (...) {
            drop_peer(peer, Status{ErrorCode::capacity_exceeded}, now, true);
            return {ErrorCode::capacity_exceeded};
        }
        bool hit_budget = false;
        const auto processed = process_peer_buffer(peer, now, &hit_budget);
        if (!processed.ok() || peer.closed) return processed;
        // Must check can_receive() before too_large: backpressure read-pause can leave
        // multiple complete frames buffered past max_frame_bytes without any single frame
        // exceeding max_frame_bytes.
        if (!peer.driver->can_receive()) break;
        if (hit_budget && has_complete_buffered_frame(peer)) break;
        if (peer.unread_size() >= config.max_frame_bytes) {
            drop_peer(peer, Status{ErrorCode::too_large}, now, true);
            return {ErrorCode::too_large};
        }
        // Short read on plaintext nonblocking TCP means the kernel receive buffer is drained;
        // exit immediately so replies flush before any extra EAGAIN recv() syscall.
        if (!peer.tls && io.bytes < read_size) break;
    }
    return Status::success();
}
Status EngineRuntime::Impl::read_pending(Pending& connection,
                                  std::uint64_t now) noexcept {
    if (connection.handshaking) {
        const auto io = connection.tls->handshake();
        if (!io.status.ok() || io.peer_closed) {
            close_pending(connection);
            const auto status = io.status.ok() ? Status{ErrorCode::tls_error} : io.status;
            report_error({}, status);
            return status;
        }
        if (!connection.tls->handshake_complete()) return Status::success();
        connection.handshaking = false;
        connection.deadline = now + config.logon_timeout_ms;
    }
    std::array<char, read_chunk_size> scratch{};
    std::size_t total = 0;
    while (!connection.closed && total < io_byte_budget) {
        const auto high_water = config.max_frame_bytes + read_chunk_size;
        if (connection.receive_buffer.size() >= high_water) {
            close_pending(connection);
            report_error({}, Status{ErrorCode::too_large});
            return {ErrorCode::too_large};
        }
        const auto available = high_water - connection.receive_buffer.size();
        const auto budget = io_byte_budget - total;
        const auto read_size = std::min({scratch.size(), available, budget});
        if (read_size == 0) break;
        const auto io = connection.tls ? connection.tls->read(std::span<char>{scratch.data(), read_size})
            : connection.stream.read(std::span<char>{scratch.data(), read_size});
        if (!io.status.ok()) {
            close_pending(connection);
            report_error({}, io.status);
            return io.status;
        }
        if (io.peer_closed) {
            close_pending(connection);
            return Status::success();
        }
        if (io.would_block || io.bytes == 0) break;
        total += io.bytes;
        try {
            connection.receive_buffer.append(scratch.data(), io.bytes);
        } catch (...) {
            close_pending(connection);
            report_error({}, Status{ErrorCode::capacity_exceeded});
            return {ErrorCode::capacity_exceeded};
        }
        const auto processed = process_pending_buffer(connection, now);
        if (!processed.ok() || connection.closed) return processed;
        if (connection.receive_buffer.size() >= config.max_frame_bytes) {
            close_pending(connection);
            report_error({}, Status{ErrorCode::too_large});
            return {ErrorCode::too_large};
        }
    }
    return Status::success();
}
WriteResult EngineRuntime::Impl::socket_writer(void* context, std::span<const char> bytes) noexcept {
    auto* peer = static_cast<Peer*>(context);
    const std::uint64_t w_t0 = (peer->telemetry_probes && peer->session && peer->session->telemetry_slot)
        ? telemetry_now_ns() : 0ULL;
    const auto result = peer->tls ? peer->tls->write(bytes) : peer->stream.write(bytes);
    if (w_t0 != 0ULL && result.bytes != 0) {
        peer->session->telemetry_slot->record_stage(TelemetryStage::write, telemetry_now_ns() - w_t0);
    }
    const auto status = result.peer_closed
        ? Status{ErrorCode::connection_closed} : result.status;
    if (result.bytes != 0 && peer->session)
        peer->session->written_bytes.fetch_add(result.bytes, std::memory_order_relaxed);
    return {result.bytes, result.would_block, status};
}
WriteResult EngineRuntime::Impl::socket_batch_writer(void* context,
    std::span<const std::span<const char>> chunks) noexcept {
    auto* peer = static_cast<Peer*>(context);
    const std::uint64_t w_t0 = (peer->telemetry_probes && peer->session && peer->session->telemetry_slot)
        ? telemetry_now_ns() : 0ULL;
    const auto result = peer->stream.write_batch(chunks);
    if (w_t0 != 0ULL && result.bytes != 0) {
        peer->session->telemetry_slot->record_stage(TelemetryStage::write, telemetry_now_ns() - w_t0);
    }
    const auto status = result.peer_closed
        ? Status{ErrorCode::connection_closed} : result.status;
    if (result.bytes != 0 && peer->session)
        peer->session->written_bytes.fetch_add(result.bytes, std::memory_order_relaxed);
    return {result.bytes, result.would_block, status};
}
Status EngineRuntime::Impl::write_peer(Peer& peer, std::uint64_t now) noexcept {
    if (peer.closed || peer.connection != Connection::connected || !peer.driver) return Status::success();
    if (io_backend && io_backend->supports_proactor() && !peer.tls) {
        if (!peer.driver->needs_write() && peer.uring_tx_offset >= peer.uring_tx_size) {
            return Status::success();
        }
        return proactor_kick_send(peer, now);
    }
    if (!peer.driver->needs_write()) return Status::success();
    const auto status = peer.tls
        ? peer.driver->flush(&socket_writer, &peer, now, io_byte_budget)
        : peer.driver->flush_batch(&socket_batch_writer, &socket_writer, &peer, now, io_byte_budget);
    if (!status.ok()) {
        drop_peer(peer, status, now, false);
        return status;
    }
    if (peer.session) peer.session->sender->unblock_commands();
    if (peer_waiting_graceful_callback(peer)) {
        detach_closed_transport(peer);
    }
    return Status::success();
}
void EngineRuntime::Impl::proactor_arm_recv(Peer& peer) noexcept {
    if (!io_backend || !io_backend->supports_proactor() || peer.closed ||
        peer.connection != Connection::connected || peer.tls || !peer.stream.valid() ||
        peer.uring_rx_in_flight || !peer.driver || !peer.driver->can_receive()) {
        return;
    }
    if (peer.unread_size() >= config.max_frame_bytes) return;
    if (peer.uring_rx_buf.empty()) {
        try {
            peer.uring_rx_buf.resize(read_chunk_size);
        } catch (...) {
            return;
        }
    }
    io_remove(peer.io_tag);
    peer.io_tag.pointer = &peer;
    const std::size_t high_water = config.max_frame_bytes + read_chunk_size;
    const std::size_t avail = high_water > peer.unread_size() ? high_water - peer.unread_size() : 0;
    const std::size_t want = std::min(peer.uring_rx_buf.size(), avail);
    if (want == 0) return;
    if (io_backend->submit_recv(peer.io_tag, peer.stream.native_handle(),
            std::span<char>{peer.uring_rx_buf.data(), want})) {
        peer.uring_rx_in_flight = true;
    }
}
Status EngineRuntime::Impl::proactor_kick_send(Peer& peer, std::uint64_t now) noexcept {
    if (!io_backend || !io_backend->supports_proactor() || peer.closed ||
        peer.connection != Connection::connected || peer.tls || !peer.stream.valid() ||
        peer.uring_tx_in_flight || !peer.driver) {
        return Status::success();
    }
    if (peer.uring_tx_offset < peer.uring_tx_size) {
        peer.io_tag.pointer = &peer;
        peer.uring_tx_submit_ns = (peer.telemetry_probes && peer.session && peer.session->telemetry_slot)
            ? telemetry_now_ns() : 0ULL;
        if (io_backend->submit_send(peer.io_tag, peer.stream.native_handle(),
                std::span<const char>{peer.uring_tx_buf.data() + peer.uring_tx_offset,
                                      peer.uring_tx_size - peer.uring_tx_offset})) {
            peer.uring_tx_in_flight = true;
        }
        return Status::success();
    }
    if (!peer.driver->needs_write()) return Status::success();
    if (peer.uring_tx_buf.empty()) {
        try {
            peer.uring_tx_buf.resize(std::max<std::size_t>(io_byte_budget, config.max_frame_bytes));
        } catch (...) {
            drop_peer(peer, Status{ErrorCode::capacity_exceeded}, now, true);
            return {ErrorCode::capacity_exceeded};
        }
    }
    peer.uring_tx_size = 0;
    peer.uring_tx_offset = 0;
    const auto staged = peer.driver->stage_tx(peer.uring_tx_buf, now);
    if (!staged.ok()) {
        drop_peer(peer, staged.status(), now, false);
        return staged.status();
    }
    if (staged.value() == 0) return Status::success();
    peer.uring_tx_size = staged.value();
    peer.io_tag.pointer = &peer;
    peer.uring_tx_submit_ns = (peer.telemetry_probes && peer.session && peer.session->telemetry_slot)
        ? telemetry_now_ns() : 0ULL;
    if (io_backend->submit_send(peer.io_tag, peer.stream.native_handle(),
            std::span<const char>{peer.uring_tx_buf.data(), peer.uring_tx_size})) {
        peer.uring_tx_in_flight = true;
    }
    return Status::success();
}
void EngineRuntime::Impl::handle_proactor_recv(Peer& peer, std::int32_t res, std::uint64_t now) noexcept {
    peer.uring_rx_in_flight = false;
    if (peer.closed || peer.connection != Connection::connected || !peer.driver) return;
    if (res == 0) {
        // Under io_uring, a peer that receives our Logout reply and immediately
        // closes its socket can produce the RX EOF CQE before our in-flight
        // Logout SEND CQE is processed. Defer EOF until the in-flight SEND CQE
        // commits so SessionState::closed is observed cleanly.
        if (peer.uring_tx_in_flight) {
            peer.uring_rx_eof_pending = true;
            return;
        }
        if (peer_waiting_graceful_callback(peer)) {
            detach_closed_transport(peer);
            return;
        }
        drop_peer(peer, Status{ErrorCode::connection_closed}, now, false);
        return;
    }
    if (res < 0) {
        const int err = -res;
        if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR || err == ECANCELED) return;
        drop_peer(peer, Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)}, now, true);
        return;
    }
    const auto n = static_cast<std::size_t>(res);
    const std::size_t high_water = config.max_frame_bytes + read_chunk_size;
    if (peer.receive_buffer.size() >= high_water) peer.compact_receive();
    try {
        peer.receive_buffer.append(peer.uring_rx_buf.data(), n);
    } catch (...) {
        drop_peer(peer, Status{ErrorCode::capacity_exceeded}, now, true);
        return;
    }
    const auto processed = process_peer_buffer(peer, now);
    if (!processed.ok() || peer.closed) return;
    const bool has_buffered = peer.unread_size() != 0 && has_complete_buffered_frame(peer);
    if (peer.driver && peer.driver->can_receive() &&
        !has_buffered && peer.unread_size() >= config.max_frame_bytes) {
        drop_peer(peer, Status{ErrorCode::too_large}, now, true);
        return;
    }
    if (!peer.closed && peer.driver &&
        (peer.driver->needs_write() || peer.uring_tx_offset < peer.uring_tx_size)) {
        (void)proactor_kick_send(peer, now);
    }
    if (!peer.closed && peer.driver && peer.driver->can_receive() && !has_buffered) {
        proactor_arm_recv(peer);
    }
}
void EngineRuntime::Impl::handle_proactor_send(Peer& peer, std::int32_t res, std::uint64_t now) noexcept {
    peer.uring_tx_in_flight = false;
    if (peer.closed || peer.connection != Connection::connected || !peer.driver) return;
    if (res < 0) {
        const int err = -res;
        if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
            if (peer.uring_tx_offset < peer.uring_tx_size && peer.stream.valid()) {
                peer.io_tag.pointer = &peer;
                peer.uring_tx_submit_ns = (peer.telemetry_probes && peer.session && peer.session->telemetry_slot)
                    ? telemetry_now_ns() : 0ULL;
                if (io_backend->submit_send(peer.io_tag, peer.stream.native_handle(),
                        std::span<const char>{peer.uring_tx_buf.data() + peer.uring_tx_offset,
                                              peer.uring_tx_size - peer.uring_tx_offset})) {
                    peer.uring_tx_in_flight = true;
                }
            }
            return;
        }
        if (err == ECANCELED) {
            peer.driver->abort_staged_tx();
            peer.uring_tx_size = 0;
            peer.uring_tx_offset = 0;
            peer.uring_tx_submit_ns = 0;
            return;
        }
        peer.driver->abort_staged_tx();
        peer.uring_tx_size = 0;
        peer.uring_tx_offset = 0;
        peer.uring_tx_submit_ns = 0;
        drop_peer(peer, Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)}, now, true);
        return;
    }
    if (res == 0) {
        peer.driver->abort_staged_tx();
        peer.uring_tx_size = 0;
        peer.uring_tx_offset = 0;
        peer.uring_tx_submit_ns = 0;
        drop_peer(peer, Status{ErrorCode::connection_closed}, now, false);
        return;
    }
    const auto written = static_cast<std::size_t>(res);
    const auto remaining = peer.uring_tx_size - peer.uring_tx_offset;
    if (written > remaining) {
        peer.driver->abort_staged_tx();
        peer.uring_tx_size = 0;
        peer.uring_tx_offset = 0;
        peer.uring_tx_submit_ns = 0;
        drop_peer(peer, Status{ErrorCode::protocol_error}, now, true);
        return;
    }
    if (peer.uring_tx_submit_ns != 0ULL && peer.session && peer.session->telemetry_slot) {
        peer.session->telemetry_slot->record_stage(TelemetryStage::write,
            telemetry_now_ns() - peer.uring_tx_submit_ns);
        peer.uring_tx_submit_ns = 0ULL;
    }
    if (peer.session) {
        peer.session->written_bytes.fetch_add(written, std::memory_order_relaxed);
    }
    const auto commit_status = peer.driver->commit_tx_written(written, now);
    if (!commit_status.ok()) {
        peer.driver->abort_staged_tx();
        peer.uring_tx_size = 0;
        peer.uring_tx_offset = 0;
        drop_peer(peer, commit_status, now, false);
        return;
    }
    if (peer.session) {
        peer.session->sender->sync_receipts(*peer.driver);
        for (const auto& lane : peer.session->sender->producer_lanes)
            if (lane) lane->sync_receipts(*peer.driver);
    }
    peer.uring_tx_offset += written;
    if (peer.uring_tx_offset < peer.uring_tx_size) {
        if (peer.stream.valid() && !peer.driver->should_close()) {
            peer.io_tag.pointer = &peer;
            peer.uring_tx_submit_ns = (peer.telemetry_probes && peer.session && peer.session->telemetry_slot)
                ? telemetry_now_ns() : 0ULL;
            if (io_backend->submit_send(peer.io_tag, peer.stream.native_handle(),
                    std::span<const char>{peer.uring_tx_buf.data() + peer.uring_tx_offset,
                                          peer.uring_tx_size - peer.uring_tx_offset})) {
                peer.uring_tx_in_flight = true;
            }
        }
        return;
    }
    peer.uring_tx_size = 0;
    peer.uring_tx_offset = 0;
    if (peer.session) peer.session->sender->unblock_commands();
    if (peer.driver->should_close()) {
        peer.uring_rx_eof_pending = false;
        if (peer_waiting_graceful_callback(peer)) {
            detach_closed_transport(peer);
            return;
        }
        drop_peer(peer, Status{ErrorCode::connection_closed}, now, false);
        return;
    }
    if (peer.uring_rx_eof_pending) {
        peer.uring_rx_eof_pending = false;
        if (peer_waiting_graceful_callback(peer)) {
            detach_closed_transport(peer);
            return;
        }
        drop_peer(peer, Status{ErrorCode::connection_closed}, now, false);
        return;
    }
    if (peer.driver->needs_write()) {
        (void)proactor_kick_send(peer, now);
    }
}
void EngineRuntime::Impl::tick_sessions(std::uint64_t now) noexcept {
    const auto wall = wall_timestamp();
    for (auto& peer_ptr : peers) {
        auto& peer = *peer_ptr;
        if (peer.closed) continue;
        if (peer.connection == Connection::connecting && now >= peer.connect_deadline) {
            drop_peer(peer, Status{ErrorCode::io_error}, now, true);
            continue;
        }
        if (peer.connection == Connection::handshaking && now >= peer.handshake_deadline) {
            drop_peer(peer, Status{ErrorCode::tls_handshake_timeout}, now, true);
            continue;
        }
        if (peer.connection != Connection::connected || !peer.driver) continue;
        const auto now_sys = current_schedule_time();
        if (!peer.settings.schedule.contains(now_sys)) {
            if (!peer.schedule_logout_sent && peer.driver->state() == SessionState::active) {
                peer.schedule_logout_sent = true;
                (void)peer.driver->logout("session schedule closed", now,
                    timestamp_view(wall, peer.settings.timestamp_precision));
            }
        } else if (peer.settings.schedule.reset_on_schedule_boundary) {
            const auto cur_win = peer.settings.schedule.window_id(now_sys);
            if (cur_win != 0) {
                if (peer.last_schedule_window_id == 0) {
                    peer.last_schedule_window_id = cur_win;
                } else if (cur_win != peer.last_schedule_window_id &&
                           !peer.schedule_logout_sent && peer.driver->state() == SessionState::active) {
                    peer.schedule_logout_sent = true;
                    (void)peer.driver->logout("schedule boundary reset", now,
                        timestamp_view(wall, peer.settings.timestamp_precision));
                }
            }
        }
        const auto flow = peer.settings.flow_control.value_or(FlowControlConfig{});
        if (!peer.driver->can_receive()) {
            if (peer.read_pause_since == 0) peer.read_pause_since = now;
            if (now >= peer.read_pause_since &&
                now - peer.read_pause_since >= flow.receive_pause_timeout_ms) {
                drop_peer(peer, Status{ErrorCode::backlog_timeout}, now, true);
                continue;
            }
        } else peer.read_pause_since = 0;
        if (peer.session && peer.session->callback_in_flight.load(std::memory_order_acquire) &&
            peer.session->callback_started_ms != 0 &&
            now >= peer.session->callback_started_ms &&
            now - peer.session->callback_started_ms >= flow.max_delivery_age_ms) {
            drop_peer(peer, Status{ErrorCode::backlog_timeout}, now, true);
            continue;
        }
        const auto status = peer.driver->tick(now,
            timestamp_view(wall, peer.settings.timestamp_precision));
        if (!status.ok()) {
            if (shutdown_started && shutdown_status.ok()) shutdown_status = status;
            drop_peer(peer, status, now, false);
            continue;
        }
        if (peer.session) {
            const auto state = peer.driver->state();
            peer.session->state.store(state, std::memory_order_release);
            if (state == SessionState::active && peer.initiator && !peer.reached_active) {
                peer.reached_active = true;
                peer.failover.on_session_active();
            }
            if (state != SessionState::active) peer.session->sender->set_active(false);
        }
        if (peer.driver->should_close()) {
            if (peer_waiting_graceful_callback(peer)) {
                detach_closed_transport(peer);
                continue;
            }
            drop_peer(peer, Status{ErrorCode::connection_closed}, now, false);
        }
    }
}
void EngineRuntime::Impl::sweep_closed() noexcept {
    pending.erase(std::remove_if(pending.begin(), pending.end(),
        [](const auto& item) { return item->closed && item->io_tag.in_flight_polls == 0; }), pending.end());
    peers.erase(std::remove_if(peers.begin(), peers.end(),
        [](const auto& item) {
            return item->closed && item->io_tag.in_flight_polls == 0 &&
                   !item->uring_rx_in_flight && !item->uring_tx_in_flight;
        }), peers.end());
}
std::uint64_t EngineRuntime::Impl::compute_deadline(std::uint64_t now) const noexcept {
    std::uint64_t deadline = now + 1000;
    for (const auto& peer : peers) {
        if (peer->closed) continue;
        if (peer->connection == Connection::disconnected && peer->initiator)
            deadline = std::min(deadline, peer->reconnect_at);
        else if (peer->connection == Connection::connecting)
            deadline = std::min(deadline, peer->connect_deadline);
        else if (peer->connection == Connection::handshaking)
            deadline = std::min(deadline, peer->handshake_deadline);
        else if (peer->connection == Connection::connected && peer->driver) {
            const auto session_deadline = peer->driver->next_deadline_ms();
            if (session_deadline != 0) deadline = std::min(deadline, session_deadline);
            const auto flow = peer->settings.flow_control.value_or(FlowControlConfig{});
            if (peer->read_pause_since != 0) {
                deadline = std::min(deadline,
                    peer->read_pause_since + flow.receive_pause_timeout_ms);
            }
            if (peer->session &&
                peer->session->callback_in_flight.load(std::memory_order_acquire) &&
                peer->session->callback_started_ms != 0) {
                deadline = std::min(deadline,
                    peer->session->callback_started_ms + flow.max_delivery_age_ms);
            }
        }
    }
    for (const auto& session : sessions) {
        if (!session || !session->sender) continue;
        const auto sender_deadline = session->sender->next_expiry_deadline();
        if (sender_deadline != 0) deadline = std::min(deadline, sender_deadline);
        for (const auto& lane : session->sender->producer_lanes) {
            if (!lane) continue;
            const auto lane_deadline = lane->next_expiry_deadline();
            if (lane_deadline != 0) deadline = std::min(deadline, lane_deadline);
        }
    }
    for (const auto& listener : listeners) {
        if (listener.accept_backoff_until != 0)
            deadline = std::min(deadline, listener.accept_backoff_until);
    }
    for (const auto& item : pending)
        if (!item->closed) deadline = std::min(deadline, item->deadline);
    if (shutdown_started) deadline = std::min(deadline, shutdown_deadline);
    return deadline;
}
Status EngineRuntime::Impl::begin_shutdown(std::uint64_t now) noexcept {
    if (!shutdown_started) {
        shutdown_started = true;
        shutdown_deadline = now + config.logout_timeout_ms;
        for (auto& listener : listeners) {
            io_remove(listener.io_tag);
            if (listener.socket) listener.socket->close();
        }
        for (auto& item : pending) {
            close_pending(*item);
        }
    }
    const auto wall = wall_timestamp();
    for (auto& peer_ptr : peers) {
        auto& peer = *peer_ptr;
        if (peer.connection == Connection::connected && peer.driver &&
            !peer.shutdown_logout_sent) {
            if (peer.session && peer.session->callback_in_flight.load(std::memory_order_acquire))
                continue;
            // A peer Logout may already have moved the session to
            // logout_pending (or completed it) just before request_stop()
            // was observed. Preserve that in-flight handshake and avoid
            // asking the core to start a second local Logout from a state
            // where it is not valid.
            if (peer.driver->should_close()) continue;
            const auto state = peer.driver->state();
            if (state != SessionState::active &&
                state != SessionState::awaiting_logon) continue;
            const auto status = peer.driver->logout("engine shutdown", now,
                timestamp_view(wall, peer.settings.timestamp_precision));
            peer.shutdown_logout_sent = true;
            if (!status.ok()) {
                if (shutdown_status.ok()) shutdown_status = status;
                const auto reported = peer.driver->status();
                if (reported.code != status.code || reported.tag != status.tag ||
                    reported.offset != status.offset) report_error(peer.name, status);
            }
        } else if (peer.connection == Connection::connecting || peer.connection == Connection::handshaking) {
            drop_peer(peer, Status{ErrorCode::engine_stopped}, now, false);
        }
    }
    return Status::success();
}
bool EngineRuntime::Impl::shutdown_complete(std::uint64_t now) noexcept {
    if (!shutdown_started) return false;
    bool callbacks_pending = false;
    for (const auto& session : sessions) {
        if (session && session->callback_in_flight.load(std::memory_order_acquire)) {
            callbacks_pending = true;
            break;
        }
    }
    if (callbacks_pending && now < shutdown_deadline) return false;
    for (auto& peer_ptr : peers) {
        auto& peer = *peer_ptr;
        if (peer.connection != Connection::connected) continue;
        if (peer.driver && peer.driver->should_close()) {
            if (peer.uring_tx_in_flight && now < shutdown_deadline) return false;
            drop_peer(peer, Status{ErrorCode::engine_stopped}, now, false);
            continue;
        }
        if (now >= shutdown_deadline) {
            const Status timeout{ErrorCode::logout_timeout};
            if (shutdown_status.ok()) shutdown_status = timeout;
            drop_peer(peer, timeout, now, true);
            continue;
        }
        return false;
    }
    return true;
}
Status EngineRuntime::Impl::initialize_run() noexcept {
    const auto initial_validation = validate_config();
    if (!initial_validation.ok()) return initial_validation;
    try {
        peers.reserve(config.max_sessions);
        pending.reserve(config.max_pending_connections);
    } catch (...) {
        return {ErrorCode::capacity_exceeded};
    }
    auto status = create_storage_directory();
    if (!status.ok()) return status;
    if (config.shared_telemetry) {
        telemetry = config.shared_telemetry;
    } else if (!config.telemetry_path.empty()) {
        auto created = TelemetryWriter::create(
            config.telemetry_path, std::max<std::size_t>(64, config.max_sessions));
        if (!created.ok()) return created.status();
        telemetry = std::move(created).value();
    }
    if (telemetry) {
        for (const auto& session : sessions) {
            register_session_telemetry(session);
        }
    }
    status = start_diagnostics();
    if (!status.ok()) return status;
    status = bind_listeners();
    if (!status.ok()) return status;
    try {
        const auto scratch_bytes = align_up(config.max_pending_sender_bytes,
            alignof(std::max_align_t));
        sender_scratch_words.resize(scratch_bytes / sizeof(std::max_align_t));
    } catch (...) {
        return {ErrorCode::capacity_exceeded};
    }
    status = start_workers();
    if (!status.ok()) return status;
    status = start_initiators();
    if (!status.ok()) return status;

    io_completions.resize(std::max<std::size_t>(
        64, 1 + listeners.size() + config.max_pending_connections + config.max_sessions * 2));
    return Status::success();
}
Status EngineRuntime::Impl::owner_iteration(std::uint32_t maximum_wait_ms) {
    std::array<char, sizeof(std::uint64_t)> wake_bytes{};
        if (wake_control) (void)wake_control->consume_wake_pending();
        auto now = monotonic_ms();
        if (has_pending_handoffs.load(std::memory_order_acquire)) {
            drain_handoffs(now);
            drain_deferred_inline_admin(now);
        }
        if (has_admin_commands.load(std::memory_order_acquire)) {
            drain_admin_commands(now);
        }
        expire_pending_commands(now);
        for (auto& peer : peers) {
            if (!peer->closed && peer->connection == Connection::connected &&
                peer->driver && peer->session) {
                process_sender_commands(*peer, now);
                if (!peer->session->sender->producer_lanes.empty())
                    process_producer_lanes(*peer, now);
                // Flush newly queued outbound frames immediately (via proactor send or write_batch/sendmsg)
                // instead of round-tripping through epoll_ctl(+EPOLLOUT) + epoll_wait.
                if (!peer->closed && peer->driver &&
                    (peer->driver->needs_write() || peer->uring_tx_offset < peer->uring_tx_size) &&
                    !(peer->tls && peer->tls->write_wants_read())) {
                    if (io_backend && io_backend->supports_proactor() && !peer->tls) {
                        (void)proactor_kick_send(*peer, now);
                    } else {
                        (void)write_peer(*peer, now);
                    }
                    if (!peer->closed && peer->driver && peer->session) {
                        peer->session->sender->sync_receipts(*peer->driver);
                        for (const auto& lane : peer->session->sender->producer_lanes)
                            if (lane) lane->sync_receipts(*peer->driver);
                    }
                }
            }
        }
        collect_worker_completions();
        const bool completed_worker = finish_worker_completions(now);
        for (auto& peer : peers) {
            if (peer->closed || !peer->driver || peer->connection != Connection::connected ||
                !peer->session || peer->session->callback_in_flight.load(std::memory_order_acquire)) continue;
            char reason[256];
            const auto size = peer->session->sender->take_logout(std::span<char>{reason, sizeof(reason)});
            if (size) {
                const auto wall = wall_timestamp();
                const auto result = peer->driver->logout({reason, *size}, now,
                    timestamp_view(wall, peer->settings.timestamp_precision));
                if (!result.ok()) report_error(peer->name, result);
            }
        }
        schedule_pending_active_callbacks();
        if (worker_failure.load(std::memory_order_acquire) ||
            diagnostic_failure.load(std::memory_order_acquire)) {
            fatal_status = Status{ErrorCode::callback_failed};
            observer_failed = true;
        }
        for (auto& peer : peers) {
            if (peer->initiator && peer->connection == Connection::disconnected &&
                !peer->uring_rx_in_flight && !peer->uring_tx_in_flight &&
                peer->io_tag.in_flight_polls == 0 &&
                !stopping.load(std::memory_order_acquire))
                (void)begin_connect(*peer, now);
        }
        now = monotonic_ms();
        if (completed_worker || !last_tick_valid || now != last_tick_ms || shutdown_started) {
            tick_sessions(now);
            last_tick_ms = now;
            last_tick_valid = true;
        }
        publish_snapshots();
        bool buffered_work = false;
        for (auto& peer : peers) {
            if (!peer->closed && peer->connection == Connection::connected &&
                peer->tls && peer->tls->pending_plaintext() != 0 &&
                peer->driver && peer->driver->can_receive()) {
                (void)read_peer(*peer, now);
                if (!peer->closed && peer->tls && peer->tls->pending_plaintext() != 0 &&
                    peer->driver && peer->driver->can_receive())
                    buffered_work = true;
            }
        }
        for (auto& item : pending) {
            if (!item->closed && item->tls && item->tls->pending_plaintext() != 0) {
                (void)read_pending(*item, now);
                if (!item->closed && item->tls && item->tls->pending_plaintext() != 0)
                    buffered_work = true;
            }
        }
        for (const auto& peer : peers) {
            if (!peer->closed && peer->connection == Connection::connected &&
                peer->session && peer->session->sender->has_ready_commands()) {
                buffered_work = true;
                break;
            }
        }
        for (auto& peer_ptr : peers) {
            auto& peer = *peer_ptr;
            if (peer.closed || peer.connection != Connection::connected ||
                peer.unread_size() == 0) continue;
            bool hit_budget = false;
            const auto buffered_status = process_peer_buffer(peer, now, &hit_budget);
            if (!buffered_status.ok() || peer.closed) continue;
            if (hit_budget && peer.driver && peer.driver->can_receive() &&
                has_complete_buffered_frame(peer)) {
                buffered_work = true;
            }
        }
        for (auto& item : pending) {
            if (!item->closed && now >= item->deadline) {
                close_pending(*item);
                report_error({}, Status{item->handshaking ? ErrorCode::tls_handshake_timeout : ErrorCode::logon_timeout});
            }
        }
        drain_deferred_inline_admin(now);
        if (stopping.load(std::memory_order_acquire)) (void)begin_shutdown(now);
        sweep_closed();
        if (observer_failed) { iteration_finished = true; return fatal_status; }
        if (shutdown_complete(now)) { iteration_finished = true; return shutdown_status; }

        // Synchronize I/O backend registrations and arm Proactor async RECV/SEND ops.
        const bool proactor = io_backend && io_backend->supports_proactor();
        io_sync_wake(wake_tag, wake_fd);
        for (auto& listener : listeners) {
            listener.io_tag.pointer = &listener;
            const bool can_accept = listener.socket && listener.socket->valid() &&
                (listener.accept_backoff_until == 0 || now >= listener.accept_backoff_until);
            io_sync(listener.io_tag,
                can_accept ? listener.socket->native_handle() : -1,
                can_accept ? io_event_read : 0U);
        }
        for (auto& item : pending) {
            item->io_tag.pointer = item.get();
            if (!item->closed && item->stream.valid()) {
                const std::uint32_t interest = item->tls && item->tls->wants_write() ? io_event_write : io_event_read;
                io_sync(item->io_tag, item->stream.native_handle(), interest);
            } else {
                io_remove(item->io_tag);
            }
        }
        for (auto& peer : peers) {
            peer->io_tag.pointer = peer.get();
            if (peer->closed || !peer->stream.valid()) {
                io_remove(peer->io_tag);
                continue;
            }
            if (proactor && !peer->tls && peer->connection == Connection::connected) {
                if (peer->driver &&
                    (peer->driver->needs_write() || peer->uring_tx_offset < peer->uring_tx_size) &&
                    !peer->uring_tx_in_flight) {
                    (void)proactor_kick_send(*peer, now);
                    if (!peer->closed && !peer->uring_tx_in_flight &&
                        peer->uring_tx_offset < peer->uring_tx_size) {
                        buffered_work = true;
                    }
                }
                if (!peer->closed && !peer->uring_rx_in_flight &&
                    peer->driver && peer->driver->can_receive() &&
                    !has_complete_buffered_frame(*peer)) {
                    proactor_arm_recv(*peer);
                }
                continue;
            }
            std::uint32_t events = 0;
            if (peer->connection == Connection::connecting) events = io_event_write;
            else if (peer->connection == Connection::handshaking) {
                events = peer->tls->wants_write() ? io_event_write : io_event_read;
            } else if (peer->connection == Connection::connected) {
                if (peer->driver && peer->driver->can_receive())
                    events = peer->tls && peer->tls->read_wants_write() ? io_event_write : io_event_read;
                if (peer->driver && peer->driver->needs_write())
                    events |= peer->tls && peer->tls->write_wants_read() ? io_event_read : io_event_write;
            }
            io_sync(peer->io_tag, peer->stream.native_handle(), events);
        }

        const auto deadline = compute_deadline(now);
        auto wait_ms = buffered_work || deadline <= now ? 0U : static_cast<unsigned>(
            std::min<std::uint64_t>(deadline - now, maximum_wait_ms));
        const bool may_block = wait_ms > 0 && io_backend &&
            io_backend->may_block();
        if (may_block && wake_control) {
            wake_control->set_sleeping(true);
            bool woke_early = wake_control->consume_wake_pending() ||
                has_pending_handoffs.load(std::memory_order_acquire) ||
                has_admin_commands.load(std::memory_order_acquire) ||
                stopping.load(std::memory_order_acquire);
            if (!woke_early) {
                for (const auto& peer : peers) {
                    if (!peer->closed && peer->connection == Connection::connected &&
                        peer->session && peer->session->sender->has_ready_commands()) {
                        woke_early = true;
                        break;
                    }
                }
            }
            if (woke_early) {
                wake_control->set_sleeping(false);
                wait_ms = 0;
            }
        }
        const int ready = io_backend->wait(io_completions, wait_ms);
        if (may_block && wake_control) {
            wake_control->set_sleeping(false);
            (void)wake_control->consume_wake_pending();
        }
        if (ready < 0) {
            if (errno == EINTR) return Status::success();
            iteration_finished = true;
            return {ErrorCode::io_error, 0, static_cast<std::size_t>(errno)};
        }
        if (ready == 0) return Status::success();

        const auto count = static_cast<std::size_t>(ready);
        const auto start = rotation % count;
        for (std::size_t offset = 0; offset < count; ++offset) {
            const auto index = (start + offset) % count;
            const auto& completion = io_completions[index];
            auto* target = completion.tag;
            if (target == nullptr) continue;
            now = monotonic_ms();
            const auto kind = static_cast<TargetKind>(target->kind);
            if (kind == TargetKind::wake) {
                while (::read(wake_fd, wake_bytes.data(), wake_bytes.size()) > 0) {}
                continue;
            }
            if (kind == TargetKind::listener) {
                auto* listener = static_cast<Listener*>(target->pointer);
                if (completion.events & io_event_error) {
                    io_remove(listener->io_tag);
                    if (listener->socket) listener->socket->close();
                    report_error(listener->config.name, Status{ErrorCode::io_error});
                    continue;
                }
                const auto listener_index = static_cast<std::size_t>(listener - listeners.data());
                const auto accepted = start_accepts(*listener, listener_index, now);
                if (!accepted.ok() && observer_failed) return fatal_status;
                continue;
            }
            if (kind == TargetKind::pending) {
                auto* item = static_cast<Pending*>(target->pointer);
                if (item->closed) continue;
                if (completion.events & io_event_error) {
                    close_pending(*item);
                    report_error({}, Status{ErrorCode::io_error});
                    if (observer_failed) { iteration_finished = true; return fatal_status; }
                    continue;
                }
                if (completion.events & (io_event_read | io_event_write | io_event_hup)) {
                    (void)read_pending(*item, now);
                    if (observer_failed) { iteration_finished = true; return fatal_status; }
                }
                continue;
            }
            auto* peer = static_cast<Peer*>(target->pointer);
            if (completion.kind == IoCompletionKind::recv_done) {
                handle_proactor_recv(*peer, completion.result, now);
                if (observer_failed) { iteration_finished = true; return fatal_status; }
                continue;
            }
            if (completion.kind == IoCompletionKind::send_done) {
                handle_proactor_send(*peer, completion.result, now);
                if (observer_failed) { iteration_finished = true; return fatal_status; }
                continue;
            }
            if (peer->closed || (peer->session && peer->session->removed.load(std::memory_order_acquire))) continue;
            const auto events = completion.events;
            if (peer->connection == Connection::connecting &&
                (events & (io_event_write | io_event_error | io_event_hup))) {
                const auto completed = peer->stream.finish_connect();
                if (completed.code == ErrorCode::need_more) continue;
                if (!completed.ok()) {
                    drop_peer(*peer, completed, now, true);
                    continue;
                }
                const auto connected = connected_peer(*peer, now);
                if (!connected.ok()) continue;
            }
            if (peer->connection == Connection::handshaking) {
                const auto progress = connected_peer(*peer, now);
                if (!progress.ok()) continue;
            }
            if (peer->connection != Connection::connected) continue;
            if (events & io_event_error) {
                if (peer_waiting_graceful_callback(*peer)) {
                    detach_closed_transport(*peer);
                    continue;
                }
                drop_peer(*peer, Status{ErrorCode::io_error}, now, true);
                continue;
            }
            if ((events & (io_event_read | io_event_hup)) ||
                (peer->tls && peer->tls->read_wants_write() && (events & io_event_write)))
                (void)read_peer(*peer, now);
            if (!peer->closed &&
                !(peer->session && peer->session->removed.load(std::memory_order_acquire)) &&
                ((peer->driver && peer->driver->needs_write() && !(peer->tls && peer->tls->write_wants_read())) ||
                 (events & io_event_write) ||
                 (peer->tls && peer->tls->write_wants_read() && (events & io_event_read))))
                (void)write_peer(*peer, now);
            if (observer_failed) { iteration_finished = true; return fatal_status; }
        }
        drain_deferred_inline_admin(monotonic_ms());
        rotation = (rotation + 1) % count;
    return Status::success();
}

} // namespace nimblefix::detail
