#include "engine_internal.hpp"

namespace nimblefix::detail {

Status EngineRuntime::Impl::enqueue_delivery(const DeliveryLease& lease,
    const std::shared_ptr<SessionControl>& session, std::uint64_t generation) noexcept {
    if (!queued || !session || lease.frame.empty()) return Status{ErrorCode::invalid_config};
    bool expected = false;
    if (!session->callback_in_flight.compare_exchange_strong(expected, true,
            std::memory_order_acq_rel)) return Status{ErrorCode::queue_full};
    std::lock_guard lock(worker_mutex);
    if (worker_stopping || !workers_started) {
        session->callback_in_flight.store(false, std::memory_order_release);
        return Status{ErrorCode::engine_stopped};
    }
    if (worker_free_count == 0 || lease.frame.size() > config.queued.max_pending_callback_bytes -
            std::min(worker_payload_bytes, config.queued.max_pending_callback_bytes)) {
        session->callback_in_flight.store(false, std::memory_order_release);
        return Status{ErrorCode::queue_full};
    }
    const auto index = worker_free_indices[--worker_free_count];
    auto& task = worker_tasks[index];
    task.session = session;
    task.generation = generation;
    task.info = lease.info;
    task.frame_size = lease.frame.size();
    task.active_callback = false;
    if (config.queued.delivery_strategy == QueuedDeliveryStrategy::descriptor_ring) {
        const auto ring_capacity = worker_ring_arena.size() / config.max_frame_bytes;
        if (index >= ring_capacity || lease.frame.size() > config.max_frame_bytes) {
            worker_free_indices[worker_free_count++] = index;
            session->callback_in_flight.store(false, std::memory_order_release);
            return Status{ErrorCode::queue_full};
        }
        task.ring_offset = index * config.max_frame_bytes;
        std::memcpy(worker_ring_arena.data() + task.ring_offset,
            lease.frame.data(), lease.frame.size());
        task.lease = DeliveryLease{lease.info, {}, lease.journal_lease};
    } else {
        task.lease = lease;
    }
    worker_payload_bytes += lease.frame.size();
    worker_ready[worker_ready_tail] = index;
    worker_ready_tail = (worker_ready_tail + 1) % worker_ready.size();
    ++worker_ready_count;
    worker_cv.notify_one();
    return Status::success();
}
Status EngineRuntime::Impl::enqueue_active_callback(
    const std::shared_ptr<SessionControl>& session, std::uint64_t generation) noexcept {
    if (!queued || !session) return Status{ErrorCode::invalid_config};
    bool expected = false;
    if (!session->callback_in_flight.compare_exchange_strong(expected, true,
            std::memory_order_acq_rel)) return Status{ErrorCode::queue_full};
    std::lock_guard lock(worker_mutex);
    if (worker_stopping || !workers_started || worker_free_count == 0) {
        session->callback_in_flight.store(false, std::memory_order_release);
        return Status{worker_stopping ? ErrorCode::engine_stopped : ErrorCode::queue_full};
    }
    const auto index = worker_free_indices[--worker_free_count];
    auto& task = worker_tasks[index];
    task.session = session;
    task.generation = generation;
    task.info = {};
    task.lease = {};
    task.ring_offset = 0;
    task.frame_size = 0;
    task.active_callback = true;
    session->callback_started_ms = monotonic_ms();
    worker_ready[worker_ready_tail] = index;
    worker_ready_tail = (worker_ready_tail + 1) % worker_ready.size();
    ++worker_ready_count;
    worker_cv.notify_one();
    return Status::success();
}
Status EngineRuntime::Impl::schedule_active_callback(
    const std::shared_ptr<SessionControl>& session, std::uint64_t generation) noexcept {
    if (!active_callback) return Status::success();
    session->callback_record_id = 0;
    session->callback_generation = generation;
    session->callback_commands_processed = 0;
    session->callback_replies_appended = 0;
    session->callback_send_failure = Status::success();
    const auto status = enqueue_active_callback(session, generation);
    if (status.ok()) session->active_callback_pending = false;
    else {
        session->callback_record_id = 0;
        session->callback_generation = 0;
        session->callback_commands_processed = 0;
        session->callback_replies_appended = 0;
        session->callback_send_failure = Status::success();
    }
    return status;
}
void EngineRuntime::Impl::schedule_pending_active_callbacks() noexcept {
    if (!queued || !active_callback) return;
    for (const auto& session : sessions) {
        if (!session || !session->active_callback_pending ||
            session->callback_in_flight.load(std::memory_order_acquire)) continue;
        auto* peer = active_peer_for(session);
        if (peer == nullptr || peer->generation != session->active_pending_generation ||
            peer->connection != Connection::connected || !peer->driver ||
            session->state.load(std::memory_order_acquire) != SessionState::active) continue;
        const auto status = schedule_active_callback(session, peer->generation);
        if (!status.ok() && status.code != ErrorCode::queue_full) {
            report_error(session->name, status);
            stopping.store(true, std::memory_order_release);
        }
    }
}
Status EngineRuntime::Impl::start_workers() noexcept {
    if (!queued) return Status::success();
    try {
        std::size_t capacity = config.queued.max_pending_callbacks;
        if (config.queued.delivery_strategy == QueuedDeliveryStrategy::descriptor_ring) {
            capacity = std::min(capacity,
                config.queued.max_pending_callback_bytes / config.max_frame_bytes);
            if (capacity == 0 || capacity > std::numeric_limits<std::size_t>::max() /
                    config.max_frame_bytes) return {ErrorCode::invalid_config};
            worker_ring_arena.resize(capacity * config.max_frame_bytes);
        }
        worker_tasks.resize(capacity);
        worker_ready.resize(capacity);
        worker_free_indices.resize(capacity);
        for (std::size_t i = 0; i < worker_tasks.size(); ++i)
            worker_free_indices[i] = worker_tasks.size() - i - 1;
        worker_free_count = worker_tasks.size();
        worker_completions.resize(config.max_sessions);
        workers.reserve(config.queued.worker_threads);
        for (std::size_t i = 0; i < config.queued.worker_threads; ++i)
            workers.emplace_back([this] { worker_loop(); });
        workers_started = true;
        return Status::success();
    } catch (...) {
        stop_workers();
        return Status{ErrorCode::capacity_exceeded};
    }
}
void EngineRuntime::Impl::stop_workers() noexcept {
    {
        std::lock_guard lock(worker_mutex);
        worker_stopping = true;
    }
    worker_cv.notify_all();
    for (auto& worker : workers) if (worker.joinable()) worker.join();
    workers.clear();
    workers_started = false;
}
void EngineRuntime::Impl::discard_stopped_worker_state() noexcept {
    for (const auto& session : sessions) {
        if (!session) continue;
        // A completed worker result may still own this session through
        // pending_completion. Shutdown discards it without acknowledging
        // the journal delivery so recovery can redeliver it.
        session->pending_completion.reset();
        session->callback_record_id = 0;
        session->callback_generation = 0;
        session->callback_commands_processed = 0;
        session->callback_replies_appended = 0;
        session->callback_send_failure = Status::success();
        session->active_callback_pending = false;
        session->active_pending_generation = 0;
        session->callback_in_flight.store(false, std::memory_order_release);
    }
    std::lock_guard lock(worker_mutex);
    for (auto& task : worker_tasks) task = {};
    for (auto& completion : worker_completions) completion = {};
    worker_ready_count = 0;
    worker_completion_count = 0;
    worker_payload_bytes = 0;
    worker_free_count = worker_free_indices.size();
}
void EngineRuntime::Impl::worker_loop() noexcept {
    std::vector<FieldView> fields;
    try { fields.resize(config.max_frame_bytes / 4 + 16); }
    catch (...) {
        worker_failure.store(true, std::memory_order_release);
        stopping.store(true, std::memory_order_release);
        wake();
        return;
    }
    for (;;) {
        std::size_t index{};
        {
            std::unique_lock lock(worker_mutex);
            worker_cv.wait(lock, [&] { return worker_stopping || worker_ready_count != 0; });
            if (worker_ready_count == 0 && worker_stopping) return;
            index = worker_ready[worker_ready_head];
            worker_ready_head = (worker_ready_head + 1) % worker_ready.size();
            --worker_ready_count;
        }
        auto& task = worker_tasks[index];
        const std::string_view wire = config.queued.delivery_strategy ==
            QueuedDeliveryStrategy::descriptor_ring
            ? std::string_view{worker_ring_arena.data() + task.ring_offset, task.frame_size}
            : task.lease.frame;
        Status callback_status{};
        std::size_t accepted_sends = 0;
        try {
            if (task.active_callback) {
                auto wall = wall_timestamp();
                SessionContext context{task.session->sender, &queued_context_send,
                    task.session->state.load(std::memory_order_acquire),
                    monotonic_ms(), timestamp_view(wall),
                    {}, task.session->sender->name,
                    task.session->sender->local_comp_id,
                    task.session->sender->remote_comp_id, task.generation};
                callback_status = active_callback
                    ? active_callback(context) : Status::success();
                accepted_sends = context.accepted_sends();
            } else {
                const WireHints eff_hints = task.session->wire_hint_pairs.empty()
                    ? wire_hints : task.session->wire_hints;
                const CodecLimits eff_limits{config.max_frame_bytes, task.session->verify_checksum};
                FrameView frame{};
                callback_status = inspect_frame(wire, frame, eff_hints, eff_limits);
                FlatMessageView message{};
                if (callback_status.ok()) callback_status = parse_flat(frame,
                    std::span<FieldView>{fields.data(), fields.size()}, message, eff_hints, eff_limits);
                if (callback_status.ok()) {
                    auto wall = wall_timestamp();
                    SessionContext context{task.session->sender, &queued_context_send,
                        task.session->state.load(std::memory_order_acquire),
                        monotonic_ms(), timestamp_view(wall),
                        task.info, task.session->sender->name,
                        task.session->sender->local_comp_id,
                        task.session->sender->remote_comp_id, task.generation};
                    callback_status = dispatch_business(context, message, task.info);
                    if (callback_status.ok()) task.session->business_deliveries.fetch_add(1, std::memory_order_relaxed);
                    accepted_sends = context.accepted_sends();
                }
            }
        } catch (...) {
            callback_status = Status{ErrorCode::callback_failed};
        }

        {
            std::lock_guard lock(worker_mutex);
            if (worker_completion_count == worker_completions.size()) {
                worker_failure.store(true, std::memory_order_release);
                stopping.store(true, std::memory_order_release);
            } else {
                worker_completions[worker_completion_tail] = DeliveryCompletion{
                    task.session, task.generation, task.info, callback_status,
                    accepted_sends, std::move(task.lease.journal_lease),
                    task.active_callback};
                worker_completion_tail = (worker_completion_tail + 1) % worker_completions.size();
                ++worker_completion_count;
            }
            worker_payload_bytes -= task.frame_size;
            worker_free_indices[worker_free_count++] = index;
            task.session.reset();
            task.lease = {};
            task.frame_size = 0;
            task.ring_offset = 0;
            task.active_callback = false;
        }
        wake();
    }
}
bool EngineRuntime::Impl::pop_worker_completion(DeliveryCompletion& result) noexcept {
    std::lock_guard lock(worker_mutex);
    if (worker_completion_count == 0) return false;
    result = std::move(worker_completions[worker_completion_head]);
    worker_completions[worker_completion_head] = {};
    worker_completion_head = (worker_completion_head + 1) % worker_completions.size();
    --worker_completion_count;
    return true;
}
std::span<char> EngineRuntime::Impl::sender_scratch() noexcept {
    if (sender_scratch_words.empty()) return {};
    return {reinterpret_cast<char*>(sender_scratch_words.data()),
        sender_scratch_words.size() * sizeof(std::max_align_t)};
}
void EngineRuntime::Impl::note_sender_command_result(SessionControl& session,
    const SenderCommandSlot& command, const Result<SendReceipt>& result) noexcept {
    if (command.dependency != 0) {
        if (command.dependency == session.callback_record_id &&
            command.generation == session.callback_generation) {
            ++session.callback_commands_processed;
            if (result.ok()) {
                ++session.callback_replies_appended;
            } else if (session.callback_send_failure.ok()) {
                session.callback_send_failure = result.status();
            }
        }
    } else if (command.generation != 0 && session.callback_record_id == 0 &&
        command.generation == session.callback_generation) {
        ++session.callback_commands_processed;
        if (result.ok()) {
            ++session.callback_replies_appended;
        } else if (session.callback_send_failure.ok()) {
            session.callback_send_failure = result.status();
        }
    }
}
void EngineRuntime::Impl::expire_pending_commands(std::uint64_t now,
    std::size_t command_budget) noexcept {
    if (sessions.empty() || command_budget == 0) return;
    std::size_t idle_sessions = 0;
    while (command_budget != 0 && idle_sessions < sessions.size()) {
        const auto session_index = pending_expiry_session_cursor % sessions.size();
        pending_expiry_session_cursor = (session_index + 1) % sessions.size();
        const auto& session = sessions[session_index];
        if (!session || !session->sender) {
            ++idle_sessions;
            continue;
        }

        auto& sender = *session->sender;
        const auto source_count = sender.producer_lanes.size() + 1;
        auto source = session->expiry_source_cursor % source_count;
        bool expired = false;
        for (std::size_t checked = 0; checked < source_count; ++checked) {
            const auto source_index = source;
            source = (source + 1) % source_count;
            session->expiry_source_cursor = source;
            if (source_index == 0) {
                const auto command = sender.expire_head(now);
                if (!command) continue;
                const Result<SendReceipt> result{Status{ErrorCode::backlog_timeout}};
                note_sender_command_result(*session, *command, result);
                report_error(session->name, result.status());
                expired = true;
                break;
            }
            const auto& lane = sender.producer_lanes[source_index - 1];
            if (!lane) continue;
            const auto command = lane->expire_head(now);
            if (!command) continue;
            report_error(session->name, Status{ErrorCode::backlog_timeout});
            expired = true;
            break;
        }
        if (expired) {
            --command_budget;
            idle_sessions = 0;
        } else {
            ++idle_sessions;
        }
    }
}
void EngineRuntime::Impl::process_sender_commands(Peer& peer, std::uint64_t now_ms,
    std::size_t command_budget) noexcept {
    if (!peer.session || !peer.driver || peer.closed) return;
    auto& sender = *peer.session->sender;
    const bool drain_in_flight = peer.session->callback_in_flight.load(std::memory_order_acquire);
    if (!sender.is_active() && !drain_in_flight) return;
    if (sender.pending_command_hint.load(std::memory_order_acquire) == 0) {
        sender.sync_receipts(*peer.driver);
        return;
    }
    auto scratch = sender_scratch();
    if (scratch.empty()) return;
    const auto wall = wall_timestamp();
    for (std::size_t processed = 0; processed < command_budget; ++processed) {
        const auto admission_now = sender.max_pending_age_ms != 0 ? monotonic_ms() : now_ms;
        if (sender.max_pending_age_ms != 0) {
            const auto expired = sender.expire_head(admission_now);
            if (expired) {
                const Result<SendReceipt> result{Status{ErrorCode::backlog_timeout}};
                note_sender_command_result(*peer.session, *expired, result);
                report_error(peer.name, result.status());
                continue;
            }
        }
        SenderCommandSlot command{};
        MessageView message{};
        if (!sender.pop(command, scratch, message)) break;
        if (sender.max_pending_age_ms != 0 &&
            pending_expired(command.accepted_ms, admission_now, sender.max_pending_age_ms)) {
            const auto overdue = sender.expire_head(admission_now);
            if (overdue) {
                const Result<SendReceipt> expired_result{Status{ErrorCode::backlog_timeout}};
                note_sender_command_result(*peer.session, *overdue, expired_result);
                report_error(peer.name, expired_result.status());
            }
            continue;
        }
        Result<SendReceipt> accepted{Status{ErrorCode::engine_stopped}};
        const bool active_callback_command = command.dependency == 0 && command.generation != 0;
        if (!sender.is_active() && command.dependency == 0 && !active_callback_command) {
            accepted = Status{ErrorCode::not_ready};
        } else if (active_callback_command && command.generation != peer.generation) {
            accepted = Status{ErrorCode::connection_closed};
        } else if (command.dependency == 0) {
            const std::uint64_t j_t0 = (peer.telemetry_probes && peer.session->telemetry_slot)
                ? telemetry_now_ns() : 0ULL;
            accepted = peer.driver->send(message, admission_now,
                timestamp_view(wall, peer.settings.timestamp_precision));
            if (j_t0 != 0ULL && accepted.ok()) {
                peer.session->telemetry_slot->record_stage(TelemetryStage::journal, telemetry_now_ns() - j_t0);
            }
        } else {
            const bool recovery = command.recovery || command.generation != peer.generation;
            const std::uint64_t j_t0 = (peer.telemetry_probes && peer.session->telemetry_slot)
                ? telemetry_now_ns() : 0ULL;
            accepted = peer.driver->send_dependent(message, admission_now,
                timestamp_view(wall, peer.settings.timestamp_precision),
                command.dependency, command.dependency_ordinal, recovery);
            if (j_t0 != 0ULL && accepted.ok()) {
                peer.session->telemetry_slot->record_stage(TelemetryStage::journal, telemetry_now_ns() - j_t0);
            }
        }
        if (accepted.ok()) {
            peer.session->outbound_frames.fetch_add(1, std::memory_order_relaxed);
        }
        if (!accepted.ok() && accepted.status().code == ErrorCode::queue_full) {
            sender.block_commands();
            break;
        }
        note_sender_command_result(*peer.session, command, accepted);
        sender.complete(command.id, accepted);
        sender.finish_command(command);
        if (!accepted.ok()) report_error(peer.name, accepted.status());
    }
    sender.sync_receipts(*peer.driver);
}
void EngineRuntime::Impl::process_producer_lanes(Peer& peer, std::uint64_t now_ms,
    std::size_t command_budget) noexcept {
    if (command_budget == 0 || !peer.session || !peer.driver || peer.closed) return;
    auto& sender = *peer.session->sender;
    if (sender.producer_lanes.empty() || !sender.is_active()) return;
    bool any_ready = false;
    for (const auto& lane : sender.producer_lanes) {
        if (lane && (lane->has_commands() || lane->pending_driver_receipts != 0)) {
            any_ready = true;
            break;
        }
    }
    if (!any_ready) return;
    auto scratch = sender_scratch();
    if (scratch.empty()) return;

    const auto lane_count = sender.producer_lanes.size();
    auto& cursor = sender.producer_lane_cursor;
    cursor %= lane_count;
    std::size_t processed = 0;
    std::size_t empty_lanes = 0;
    const auto wall = wall_timestamp();
    while (processed < command_budget && empty_lanes < lane_count) {
        const auto lane_index = cursor;
        cursor = (cursor + 1) % lane_count;
        const auto& lane = sender.producer_lanes[lane_index];
        if (!lane) {
            ++empty_lanes;
            continue;
        }
        const auto admission_now = lane->max_pending_age_ms != 0 ? monotonic_ms() : now_ms;
        if (lane->max_pending_age_ms != 0) {
            const auto expired = lane->expire_head(admission_now);
            if (expired) {
                empty_lanes = 0;
                ++processed;
                report_error(peer.name, Status{ErrorCode::backlog_timeout});
                continue;
            }
        }
        ProducerLaneCommandSlot command{};
        MessageView message{};
        if (!lane->peek(command, scratch, message)) {
            ++empty_lanes;
            continue;
        }
        empty_lanes = 0;
        if (lane->max_pending_age_ms != 0 &&
            pending_expired(command.accepted_ms, admission_now, lane->max_pending_age_ms)) {
            if (lane->expire_head(admission_now)) report_error(peer.name, Status{ErrorCode::backlog_timeout});
            ++processed;
            continue;
        }
        const std::uint64_t j_t0 = (peer.telemetry_probes && peer.session->telemetry_slot)
            ? telemetry_now_ns() : 0ULL;
        auto accepted = peer.driver->send(message, admission_now,
            timestamp_view(wall, peer.settings.timestamp_precision));
        if (j_t0 != 0ULL && accepted.ok()) {
            peer.session->telemetry_slot->record_stage(TelemetryStage::journal, telemetry_now_ns() - j_t0);
        }
        if (!accepted.ok() && accepted.status().code == ErrorCode::queue_full) {
            sender.block_commands();
            break;
        }
        if (accepted.ok()) {
            peer.session->outbound_frames.fetch_add(1, std::memory_order_relaxed);
        }
        const auto send_status = accepted.status();
        const bool send_ok = accepted.ok();
        lane->finish(command, std::move(accepted));
        ++processed;
        if (!send_ok) report_error(peer.name, send_status);
    }
    for (const auto& lane : sender.producer_lanes)
        if (lane) lane->sync_receipts(*peer.driver);
}
void EngineRuntime::Impl::collect_worker_completions() noexcept {
    if (!queued) return;
    DeliveryCompletion completion{};
    while (pop_worker_completion(completion)) {
        auto target = std::move(completion.session);
        if (!target) continue;
        // Discard late completions for dynamically removed sessions without creating
        // a SessionControl -> pending_completion cycle or committing delivery markers.
        if (target->removed.load(std::memory_order_acquire)) {
            target->callback_in_flight.store(false, std::memory_order_release);
            completion = DeliveryCompletion{};
            continue;
        }
        if (target->pending_completion) {
            worker_failure.store(true, std::memory_order_release);
            stopping.store(true, std::memory_order_release);
            completion = DeliveryCompletion{};
            continue;
        }
        // completion.session is already moved-from (null), preventing any self-reference cycle.
        target->pending_completion = std::move(completion);
    }
    if (worker_failure.load(std::memory_order_acquire)) {
        fatal_status = Status{ErrorCode::callback_failed};
        observer_failed = true;
    }
}
EngineRuntime::Impl::Peer* EngineRuntime::Impl::active_peer_for(const std::shared_ptr<SessionControl>& session) noexcept {
    for (auto& peer : peers) {
        if (!peer->closed && peer->session == session) return peer.get();
    }
    return nullptr;
}
bool EngineRuntime::Impl::finish_worker_completions(std::uint64_t now) noexcept {
    if (!queued) return false;
    bool completed_any = false;
    const auto wall = wall_timestamp();
    for (const auto& session : sessions) {
        if (!session || !session->pending_completion) continue;
        const auto& completion = *session->pending_completion;
        auto* peer = active_peer_for(session);
        const bool same_delivery = peer != nullptr && peer->generation == completion.generation &&
            peer->driver && (completion.active_callback
                ? peer->deferred_delivery_id == 0 &&
                    (session->state.load(std::memory_order_acquire) == SessionState::active ||
                     peer->driver->state() == SessionState::closed ||
                     peer->driver->state() == SessionState::logout_pending)
                : peer->deferred_delivery_id == completion.info.record_id);
        if (same_delivery) {
            if (session->callback_commands_processed < completion.accepted_sends) continue;
            Status completion_status = completion.status;
            if (session->callback_commands_processed != completion.accepted_sends && completion_status.ok())
                completion_status = Status{ErrorCode::protocol_error};
            if (!session->callback_send_failure.ok()) completion_status = session->callback_send_failure;
            if (session->callback_replies_appended != completion.accepted_sends && completion_status.ok())
                completion_status = Status{ErrorCode::callback_failed};
            Status status{};
            if (completion.active_callback) {
                status = peer->driver->complete_active(completion_status,
                    now, timestamp_view(wall));
            } else {
                peer->deferred_delivery_id = 0;
                status = peer->driver->complete_delivery(completion.info,
                    completion_status, completion.accepted_sends, now, timestamp_view(wall));
            }
            if (!status.ok()) {
                const auto driver_status = peer->driver->status();
                if (driver_status.code != status.code || driver_status.tag != status.tag ||
                    driver_status.offset != status.offset) report_error(peer->name, status);
                drop_peer(*peer, status, now, false);
            }
        } else {
            // The callback finished after its connection generation was
            // discarded. Its journal record stays incomplete and will be
            // redelivered after reconnect; never commit its old marker.
            report_error(session->name, Status{ErrorCode::connection_closed});
        }
        session->pending_completion.reset();
        session->callback_record_id = 0;
        session->callback_generation = 0;
        session->callback_commands_processed = 0;
        session->callback_replies_appended = 0;
        session->callback_send_failure = Status::success();
        session->callback_in_flight.store(false, std::memory_order_release);
        completed_any = true;
    }
    return completed_any;
}
bool EngineRuntime::Impl::workers_idle() const noexcept {
    if (!queued) return true;
    std::lock_guard lock(worker_mutex);
    return worker_ready_count == 0 && worker_payload_bytes == 0 &&
        worker_completion_count == 0;
}
Status EngineRuntime::Impl::start_diagnostics() noexcept {
    if (!error_callback) return Status::success();
    try {
        diagnostic_records.resize(config.diagnostic_capacity);
        diagnostic_thread = std::thread([this] {
            while (true) {
                DiagnosticRecord record;
                {
                    std::unique_lock lock(diagnostic_mutex);
                    diagnostic_cv.wait(lock, [this] { return diagnostic_stopping || diagnostic_count != 0; });
                    if (diagnostic_count == 0 && diagnostic_stopping) break;
                    record = diagnostic_records[diagnostic_head];
                    diagnostic_head = (diagnostic_head + 1) % diagnostic_records.size();
                    --diagnostic_count;
                }
                try {
                    error_callback(ErrorEvent{std::string{record.name.data(), record.name_size}, record.status, error_operation(record.status)});
                } catch (...) {
                    diagnostic_failure.store(true, std::memory_order_release);
                    stopping.store(true, std::memory_order_release);
                    wake();
                    break;
                }
            }
        });
        return Status::success();
    } catch (...) { return {ErrorCode::capacity_exceeded}; }
}
void EngineRuntime::Impl::stop_diagnostics() noexcept {
    {
        std::lock_guard lock(diagnostic_mutex);
        diagnostic_stopping = true;
    }
    diagnostic_cv.notify_one();
    if (diagnostic_thread.joinable()) diagnostic_thread.join();
}
void EngineRuntime::Impl::report_error(std::string_view name, Status status) noexcept {
    if (status.ok()) return;
    for (const auto& session : sessions) if (session && session->name == name) {
        session->last_error_tag.store(status.tag, std::memory_order_relaxed);
        session->last_error_offset.store(status.offset, std::memory_order_relaxed);
        session->last_error.store(status.code, std::memory_order_release);
        if (session->telemetry_slot != nullptr && !session->removed.load(std::memory_order_acquire))
            session->telemetry_slot->inc_error();
        break;
    }
    if (!error_callback) return;
    {
        std::lock_guard lock(diagnostic_mutex);
        if (diagnostic_records.empty() || diagnostic_count == diagnostic_records.size()) {
            diagnostics_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto& record = diagnostic_records[diagnostic_tail];
        record.name_size = std::min(name.size(), record.name.size() - 1);
        std::copy_n(name.data(), record.name_size, record.name.data());
        record.status = status;
        diagnostic_tail = (diagnostic_tail + 1) % diagnostic_records.size();
        ++diagnostic_count;
    }
    diagnostic_cv.notify_one();
}

} // namespace nimblefix::detail
