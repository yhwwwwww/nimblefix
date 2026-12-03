#include "engine_internal.hpp"

namespace nimblefix {
namespace detail {

void EngineRuntime::Impl::enqueue_handoff(HandoffItem item) noexcept {
    try {
        {
            std::lock_guard lock(handoff_mutex);
            incoming_handoffs.push_back(std::move(item));
            has_pending_handoffs.store(true, std::memory_order_release);
        }
        wake();
    } catch (...) {
        // Item's RAII TcpStream closes cleanly on failure.
    }
}
void EngineRuntime::Impl::drain_handoffs(std::uint64_t now) noexcept {
    std::vector<HandoffItem> batch;
    {
        std::lock_guard lock(handoff_mutex);
        if (incoming_handoffs.empty()) {
            has_pending_handoffs.store(false, std::memory_order_release);
            return;
        }
        batch.swap(incoming_handoffs);
        has_pending_handoffs.store(false, std::memory_order_release);
    }
    for (auto& item : batch) {
        std::size_t listener_idx = no_index;
        for (std::size_t i = 0; i < listeners.size(); ++i) {
            if (listeners[i].config.name == item.listener_name) {
                listener_idx = i;
                break;
            }
        }
        if (listener_idx == no_index || pending.size() >= config.max_pending_connections) continue;
        try {
            auto connection = std::make_unique<Pending>();
            connection->listener_index = listener_idx;
            connection->stream = std::move(item.stream);
            connection->tls = std::move(item.tls);
            connection->handshaking = false;
            connection->receive_buffer = std::move(item.receive_buffer);
            connection->deadline = now + config.logon_timeout_ms;
            auto* raw = connection.get();
            pending.push_back(std::move(connection));
            (void)process_pending_buffer(*raw, now);
        } catch (...) {}
    }
}
Status EngineRuntime::Impl::apply_offline_session_config(std::string_view session_name,
    SessionConfig& out_cfg, std::shared_ptr<SessionControl>& out_ctrl) const noexcept {
    for (std::size_t i = 0; i < initiators.size(); ++i) {
        if (initiators[i].name != session_name) continue;
        const auto& decl = initiators[i];
        Peer tmp{};
        tmp.name = decl.name;
        tmp.local_comp_id = decl.sender_comp_id;
        tmp.remote_comp_id = decl.target_comp_id;
        tmp.settings = decl.settings;
        out_cfg = make_session_config(tmp, SessionRole::initiator);
        out_cfg.tls_verified = decl.tls.enabled;
        out_ctrl = initiator_sessions[i];
        return Status::success();
    }
    for (const auto& acc : acceptors) {
        if (acc.config.name != session_name) continue;
        Peer tmp{};
        tmp.name = acc.config.name;
        tmp.local_comp_id = acc.config.local_comp_id;
        tmp.remote_comp_id = acc.config.remote_comp_id;
        tmp.settings = acc.config.settings;
        out_cfg = make_session_config(tmp, SessionRole::acceptor);
        out_cfg.tls_verified = acc.listener_index < listeners.size() &&
            listeners[acc.listener_index].config.tls.enabled;
        out_ctrl = acc.session;
        return Status::success();
    }
    return Status{ErrorCode::invalid_value};
}
Status EngineRuntime::Impl::apply_offline_acceptor_reset(Acceptor& acc, std::string_view reason) noexcept {
    if (const auto dir_st = create_storage_directory(); !dir_st.ok()) return dir_st;
    Peer tmp{};
    tmp.name = acc.config.name;
    tmp.local_comp_id = acc.config.local_comp_id;
    tmp.remote_comp_id = acc.config.remote_comp_id;
    tmp.settings = acc.config.settings;
    auto cfg = make_session_config(tmp, SessionRole::acceptor);
    cfg.tls_verified = acc.listener_index < listeners.size() &&
        listeners[acc.listener_index].config.tls.enabled;
    auto opened = SessionDriver::create(std::move(cfg));
    if (!opened.ok()) return opened.status();
    const auto st = opened.value().reset_epoch_offline(reason);
    if (st.ok() && acc.session) {
        acc.session->next_inbound_seq.store(opened.value().next_inbound_seq(), std::memory_order_relaxed);
        acc.session->next_outbound_seq.store(opened.value().next_outbound_seq(), std::memory_order_relaxed);
    }
    return st;
}
Result<SessionHandle> EngineRuntime::Impl::add_initiator_impl(InitiatorConfig cfg,
                                                       bool running_now) noexcept {
    if (!plain_identifier(cfg.name, 128) ||
        !plain_identifier(cfg.sender_comp_id, 64) ||
        !plain_identifier(cfg.target_comp_id, 64) ||
        cfg.sender_comp_id == cfg.target_comp_id ||
        !cfg.connection_strategy.validate().ok() ||
        cfg.endpoints.size() > 16 ||
        initiators.size() + acceptors.size() >= config.max_sessions)
        return Status{ErrorCode::invalid_config};
    if (!cfg.socket_options.local_bind_ip.empty() &&
        !is_numeric_host(cfg.socket_options.local_bind_ip, true))
        return Status{ErrorCode::invalid_config};
    if (cfg.tls.enabled && io_backend && io_backend->uses_custom_transport())
        return Status{ErrorCode::unsupported};
    if (cfg.endpoints.empty()) {
        if (!is_numeric_host(cfg.endpoint.host) || cfg.endpoint.port == 0)
            return Status{ErrorCode::invalid_config};
    } else {
        for (const auto& ep : cfg.endpoints) {
            if (!is_numeric_host(ep.host) || ep.port == 0)
                return Status{ErrorCode::invalid_config};
        }
    }
    if (running_now) {
        if (const auto valid_settings = validate_session_settings(cfg.settings, false, cfg.tls.enabled);
            !valid_settings.ok())
            return valid_settings;
        if (cfg.settings.flow_control &&
            (cfg.settings.flow_control->max_pending_bytes < config.max_frame_bytes * 3 ||
             cfg.settings.flow_control->max_pending_inbound_bytes < config.max_frame_bytes))
            return Status{ErrorCode::invalid_config};
    }
    for (const auto& current : initiators)
        if (current.name == cfg.name ||
            (current.sender_comp_id == cfg.sender_comp_id &&
             current.target_comp_id == cfg.target_comp_id &&
             same_identity_options(current.settings, cfg.settings)))
            return Status{ErrorCode::invalid_config};
    for (const auto& current : acceptors)
        if (current.config.name == cfg.name ||
            (current.config.local_comp_id == cfg.sender_comp_id &&
             current.config.remote_comp_id == cfg.target_comp_id &&
             same_identity_options(current.config.settings, cfg.settings)))
            return Status{ErrorCode::invalid_config};
    try {
        const auto name = cfg.name;
        if (!running_now) {
            initiators.reserve(initiators.size() + 1);
            initiator_sessions.reserve(initiator_sessions.size() + 1);
            auto control = make_session_control(name, cfg.sender_comp_id, cfg.target_comp_id, cfg.settings);
            initiators.push_back(std::move(cfg));
            initiator_sessions.push_back(control);
            return SessionHandle{name, control->sender};
        }

        // Runtime dynamic addition: prepare Peer & TLS context before mutating vectors.
        auto peer = std::make_unique<Peer>();
        peer->initiator = true;
        peer->name = cfg.name;
        peer->local_comp_id = cfg.sender_comp_id;
        peer->remote_comp_id = cfg.target_comp_id;
        std::vector<TcpEndpoint> eps = cfg.endpoints;
        if (eps.empty()) eps.push_back(cfg.endpoint);
        peer->endpoint = eps.front();
        peer->failover.configure(std::move(eps), cfg.connection_strategy, config.reconnect_delay_ms);
        peer->socket_options = cfg.socket_options;
        peer->settings = cfg.settings;
        peer->last_schedule_window_id = peer->settings.schedule.window_id(current_schedule_time());
        peer->tls_config = cfg.tls;
        if (cfg.tls.enabled) {
            auto context = TlsContext::create(cfg.tls, false);
            if (!context.ok()) return context.status();
            peer->tls_context = std::move(context).value();
        }
        peer->receive_buffer.reserve(config.max_frame_bytes + read_chunk_size);

        initiators.reserve(initiators.size() + 1);
        initiator_sessions.reserve(initiator_sessions.size() + 1);
        peers.reserve(peers.size() + 1);
        const std::size_t needed_completions =
            std::max<std::size_t>(64, 1 + listeners.size() + config.max_pending_connections +
                                      (initiators.size() + acceptors.size() + 1) * 2);
        if (io_completions.size() < needed_completions) io_completions.resize(needed_completions);

        auto control = make_session_control(name, cfg.sender_comp_id, cfg.target_comp_id, cfg.settings);
        control->sender->freeze_producer_lanes();
        register_session_telemetry(control);
        peer->session = control;
        auto opened = open_driver(*peer, SessionRole::initiator);
        if (!opened.ok()) {
            report_error(peer->name, opened);
            peer->disabled = true;
            control->state.store(SessionState::failed, std::memory_order_release);
        }
        initiators.push_back(std::move(cfg));
        initiator_sessions.push_back(control);
        peers.push_back(std::move(peer));
        return SessionHandle{name, control->sender};
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}
Result<SessionHandle> EngineRuntime::Impl::add_acceptor_impl(AcceptorConfig cfg,
                                                      bool running_now) noexcept {
    if (!plain_identifier(cfg.name, 128) ||
        !plain_identifier(cfg.local_comp_id, 64) ||
        !plain_identifier(cfg.remote_comp_id, 64) ||
        cfg.local_comp_id == cfg.remote_comp_id ||
        initiators.size() + acceptors.size() >= config.max_sessions)
        return Status{ErrorCode::invalid_config};
    std::size_t listener_index = no_index;
    for (std::size_t i = 0; i < listeners.size(); ++i)
        if (listeners[i].config.name == cfg.listener) listener_index = i;
    if (listener_index == no_index) return Status{ErrorCode::invalid_config};
    if (running_now) {
        if (const auto valid_settings = validate_session_settings(
                cfg.settings, true, listeners[listener_index].config.tls.enabled);
            !valid_settings.ok())
            return valid_settings;
        if (cfg.settings.flow_control &&
            (cfg.settings.flow_control->max_pending_bytes < config.max_frame_bytes * 3 ||
             cfg.settings.flow_control->max_pending_inbound_bytes < config.max_frame_bytes))
            return Status{ErrorCode::invalid_config};
    }
    for (const auto& current : acceptors)
        if (current.config.name == cfg.name ||
            (current.config.local_comp_id == cfg.local_comp_id &&
             current.config.remote_comp_id == cfg.remote_comp_id &&
             (same_identity_options(current.config.settings, cfg.settings) ||
              (current.listener_index == listener_index &&
               current.config.settings.version == cfg.settings.version))))
            return Status{ErrorCode::invalid_config};
    for (const auto& current : initiators)
        if (current.name == cfg.name ||
            (current.sender_comp_id == cfg.local_comp_id &&
             current.target_comp_id == cfg.remote_comp_id &&
             same_identity_options(current.settings, cfg.settings)))
            return Status{ErrorCode::invalid_config};
    try {
        const auto name = cfg.name;
        acceptors.reserve(acceptors.size() + 1);
        if (running_now) {
            const std::size_t needed_completions =
                std::max<std::size_t>(64, 1 + listeners.size() + config.max_pending_connections +
                                          (initiators.size() + acceptors.size() + 1) * 2);
            if (io_completions.size() < needed_completions) io_completions.resize(needed_completions);
        }
        const auto init_win = running_now ? cfg.settings.schedule.window_id(current_schedule_time()) : 0;
        auto control = make_session_control(name, cfg.local_comp_id, cfg.remote_comp_id, cfg.settings);
        if (running_now) {
            control->sender->freeze_producer_lanes();
            register_session_telemetry(control);
        }
        acceptors.push_back(Acceptor{std::move(cfg), listener_index, nullptr, control, init_win, false, {}});
        return SessionHandle{name, control->sender};
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}
Status EngineRuntime::Impl::remove_session_impl(std::string_view session_name,
                                         std::uint64_t now, bool running_now) noexcept {
    for (std::size_t i = 0; i < initiators.size(); ++i) {
        if (initiators[i].name != session_name) continue;
        auto ctrl = initiator_sessions[i];
        if (ctrl) {
            ctrl->removed.store(true, std::memory_order_release);
            ctrl->pending_completion.reset();
            if (ctrl->sender) ctrl->sender->mark_stopped();
            retire_session_telemetry(ctrl);
        }
        if (running_now) {
            for (auto& p : peers) {
                if (p && !p->closed && p->initiator && p->name == session_name) {
                    if (p->connection != Connection::disconnected) {
                        drop_peer(*p, Status{ErrorCode::engine_stopped}, now, false);
                    } else {
                        cancel_peer_proactor(*p);
                        io_remove(p->io_tag);
                        p->driver.reset();
                    }
                    p->disabled = true;
                    p->closed = true;
                    break;
                }
            }
        }
        initiators.erase(initiators.begin() + static_cast<std::ptrdiff_t>(i));
        initiator_sessions.erase(initiator_sessions.begin() + static_cast<std::ptrdiff_t>(i));
        {
            std::lock_guard lock(sessions_mutex);
            sessions.erase(std::remove_if(sessions.begin(), sessions.end(),
                [&](const auto& s) { return s && s->name == session_name; }), sessions.end());
        }
        if (running_now && inline_callback_depth == 0) sweep_closed();
        return Status::success();
    }
    for (std::size_t i = 0; i < acceptors.size(); ++i) {
        if (acceptors[i].config.name != session_name) continue;
        auto ctrl = acceptors[i].session;
        if (ctrl) {
            ctrl->removed.store(true, std::memory_order_release);
            ctrl->pending_completion.reset();
            if (ctrl->sender) ctrl->sender->mark_stopped();
            retire_session_telemetry(ctrl);
        }
        if (running_now && acceptors[i].active != nullptr && !acceptors[i].active->closed) {
            Peer* active = acceptors[i].active;
            active->acceptor_index = no_index;
            acceptors[i].active = nullptr;
            drop_peer(*active, Status{ErrorCode::engine_stopped}, now, false);
            active->closed = true;
        }
        // Keep acceptor_index invariant valid across all live acceptor peers.
        for (auto& p : peers) {
            if (!p || p->initiator || p->acceptor_index == no_index) continue;
            if (p->acceptor_index == i) p->acceptor_index = no_index;
            else if (p->acceptor_index > i) --p->acceptor_index;
        }
        acceptors.erase(acceptors.begin() + static_cast<std::ptrdiff_t>(i));
        {
            std::lock_guard lock(sessions_mutex);
            sessions.erase(std::remove_if(sessions.begin(), sessions.end(),
                [&](const auto& s) { return s && s->name == session_name; }), sessions.end());
        }
        if (running_now && inline_callback_depth == 0) sweep_closed();
        return Status::success();
    }
    return Status{ErrorCode::invalid_value};
}
Status EngineRuntime::Impl::register_remote_route_impl(std::string_view listener_name,
                                                RemoteRoute route) noexcept {
    if (route.target == nullptr) return Status{ErrorCode::invalid_config};
    if (io_backend && io_backend->uses_custom_transport())
        return Status{ErrorCode::unsupported};
    std::size_t listener_idx = no_index;
    for (std::size_t i = 0; i < listeners.size(); ++i) {
        if (listeners[i].config.name == listener_name) {
            listener_idx = i;
            break;
        }
    }
    if (listener_idx == no_index) return Status{ErrorCode::invalid_config};
    for (const auto& existing : remote_routes) {
        if (existing.listener_index == listener_idx && existing.version == route.version &&
            existing.local_comp_id == route.local_comp_id &&
            existing.remote_comp_id == route.remote_comp_id)
            return Status{ErrorCode::invalid_config};
    }
    try {
        route.listener_index = listener_idx;
        remote_routes.push_back(std::move(route));
        return Status::success();
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}
Status EngineRuntime::Impl::unregister_remote_route_impl(std::string_view listener_name,
                                                  FixVersion version,
                                                  std::string_view local_comp_id,
                                                  std::string_view remote_comp_id) noexcept {
    std::size_t listener_idx = no_index;
    for (std::size_t i = 0; i < listeners.size(); ++i) {
        if (listeners[i].config.name == listener_name) {
            listener_idx = i;
            break;
        }
    }
    if (listener_idx == no_index) return Status{ErrorCode::invalid_value};
    for (auto it = remote_routes.begin(); it != remote_routes.end(); ++it) {
        if (it->listener_index == listener_idx && it->version == version &&
            it->local_comp_id == local_comp_id && it->remote_comp_id == remote_comp_id) {
            remote_routes.erase(it);
            return Status::success();
        }
    }
    return Status{ErrorCode::invalid_value};
}
Status EngineRuntime::Impl::execute_admin_command(AdminCommand& cmd, std::uint64_t now,
                                           std::optional<SessionHandle>* out_handle) noexcept {
    if (cmd.kind == AdminCommandKind::add_initiator) {
        if (!cmd.initiator_config) return Status{ErrorCode::invalid_config};
        auto res = add_initiator_impl(std::move(*cmd.initiator_config), true);
        if (!res.ok()) return res.status();
        if (out_handle != nullptr) out_handle->emplace(std::move(res).value());
        return Status::success();
    }
    if (cmd.kind == AdminCommandKind::add_acceptor) {
        if (!cmd.acceptor_config) return Status{ErrorCode::invalid_config};
        auto res = add_acceptor_impl(std::move(*cmd.acceptor_config), true);
        if (!res.ok()) return res.status();
        if (out_handle != nullptr) out_handle->emplace(std::move(res).value());
        return Status::success();
    }
    if (cmd.kind == AdminCommandKind::remove_session) {
        return remove_session_impl(cmd.session_name, now, true);
    }
    if (cmd.kind == AdminCommandKind::register_remote_route) {
        return register_remote_route_impl(cmd.route_listener_name, std::move(cmd.remote_route));
    }
    if (cmd.kind == AdminCommandKind::unregister_remote_route) {
        return unregister_remote_route_impl(cmd.route_listener_name, cmd.remote_route.version,
            cmd.remote_route.local_comp_id, cmd.remote_route.remote_comp_id);
    }

    Peer* initiator_peer = nullptr;
    Acceptor* target_acceptor = nullptr;
    for (auto& p : peers) {
        if (p && !p->closed && p->initiator && p->name == cmd.session_name) {
            initiator_peer = p.get();
            break;
        }
    }
    if (initiator_peer == nullptr) {
        for (auto& acc : acceptors) {
            if (acc.config.name == cmd.session_name) {
                target_acceptor = &acc;
                break;
            }
        }
    }
    if (initiator_peer == nullptr && target_acceptor == nullptr)
        return Status{ErrorCode::invalid_value};

    const auto wall = wall_timestamp();
    switch (cmd.kind) {
    case AdminCommandKind::activate_session: {
        if (initiator_peer != nullptr) {
            if (initiator_peer->session) {
                initiator_peer->session->deactivated.store(false, std::memory_order_release);
            }
            if (initiator_peer->connection == Connection::disconnected && !initiator_peer->disabled) {
                initiator_peer->failover.on_session_active();
                initiator_peer->reconnect_at = now;
            }
            return Status::success();
        }
        if (target_acceptor->session) {
            target_acceptor->session->deactivated.store(false, std::memory_order_release);
        }
        return Status::success();
    }
    case AdminCommandKind::deactivate_session: {
        if (initiator_peer != nullptr) {
            if (initiator_peer->session) {
                initiator_peer->session->deactivated.store(true, std::memory_order_release);
            }
            if (initiator_peer->connection == Connection::connected && initiator_peer->driver) {
                const auto st = initiator_peer->driver->state();
                if (st == SessionState::active || st == SessionState::awaiting_logon) {
                    (void)initiator_peer->driver->logout(cmd.reason, now,
                        timestamp_view(wall, initiator_peer->settings.timestamp_precision));
                    if (initiator_peer->driver->needs_write()) (void)write_peer(*initiator_peer, now);
                }
            } else if (initiator_peer->connection != Connection::disconnected) {
                drop_peer(*initiator_peer, Status{ErrorCode::connection_closed}, now, false);
            }
            return Status::success();
        }
        if (target_acceptor->session) {
            target_acceptor->session->deactivated.store(true, std::memory_order_release);
        }
        if (target_acceptor->active != nullptr && !target_acceptor->active->closed) {
            auto* active = target_acceptor->active;
            if (active->connection == Connection::connected && active->driver) {
                const auto st = active->driver->state();
                if (st == SessionState::active || st == SessionState::awaiting_logon) {
                    (void)active->driver->logout(cmd.reason, now,
                        timestamp_view(wall, active->settings.timestamp_precision));
                    if (active->driver->needs_write()) (void)write_peer(*active, now);
                }
            } else {
                drop_peer(*active, Status{ErrorCode::connection_closed}, now, false);
            }
        }
        return Status::success();
    }
    case AdminCommandKind::logout: {
        Peer* active = initiator_peer != nullptr ? initiator_peer : target_acceptor->active;
        if (active == nullptr || active->closed || active->connection != Connection::connected || !active->driver)
            return Status{ErrorCode::not_ready};
        const auto st = active->driver->logout(cmd.reason, now,
            timestamp_view(wall, active->settings.timestamp_precision));
        if (st.ok() && active->driver->needs_write()) (void)write_peer(*active, now);
        return st;
    }
    case AdminCommandKind::reconnect: {
        if (initiator_peer != nullptr) {
            if (initiator_peer->connection != Connection::disconnected) {
                drop_peer(*initiator_peer, Status{ErrorCode::connection_closed}, now, false);
            }
            initiator_peer->disabled = false;
            initiator_peer->failover.on_session_active();
            initiator_peer->reconnect_at = now;
            if (initiator_peer->session &&
                initiator_peer->session->state.load(std::memory_order_acquire) == SessionState::failed) {
                initiator_peer->session->state.store(SessionState::disconnected, std::memory_order_release);
            }
            return Status::success();
        }
        if (target_acceptor->active != nullptr && !target_acceptor->active->closed) {
            drop_peer(*target_acceptor->active, Status{ErrorCode::connection_closed}, now, false);
        }
        return Status::success();
    }
    case AdminCommandKind::sequence_reset: {
        const std::string_view reason = cmd.reason.empty()
            ? std::string_view{"admin sequence reset"} : std::string_view{cmd.reason};
        if (initiator_peer != nullptr) {
            if (!initiator_peer->settings.allow_sequence_reset)
                return Status{ErrorCode::sequence_reset_denied, tag::reset_seq_num_flag};
            initiator_peer->pending_admin_reset = true;
            initiator_peer->pending_admin_reset_reason = std::string{reason};
            if (initiator_peer->connection == Connection::connected && initiator_peer->driver) {
                const auto st = initiator_peer->driver->state();
                if (st == SessionState::active || st == SessionState::awaiting_logon) {
                    (void)initiator_peer->driver->logout(reason, now,
                        timestamp_view(wall, initiator_peer->settings.timestamp_precision));
                    if (initiator_peer->driver->needs_write()) (void)write_peer(*initiator_peer, now);
                }
            } else if (initiator_peer->connection == Connection::disconnected) {
                initiator_peer->disabled = false;
                initiator_peer->reconnect_at = now;
            }
            return Status::success();
        }
        if (!target_acceptor->config.settings.allow_sequence_reset)
            return Status{ErrorCode::sequence_reset_denied, tag::reset_seq_num_flag};
        if (target_acceptor->active != nullptr && !target_acceptor->active->closed &&
            target_acceptor->active->connection == Connection::connected &&
            target_acceptor->active->driver) {
            target_acceptor->pending_offline_reset = true;
            target_acceptor->pending_offline_reset_reason = std::string{reason};
            const auto st = target_acceptor->active->driver->state();
            if (st == SessionState::active || st == SessionState::awaiting_logon) {
                (void)target_acceptor->active->driver->logout(reason, now,
                    timestamp_view(wall, target_acceptor->active->settings.timestamp_precision));
                if (target_acceptor->active->driver->needs_write())
                    (void)write_peer(*target_acceptor->active, now);
            }
            return Status::success();
        }
        return apply_offline_acceptor_reset(*target_acceptor, reason);
    }
    case AdminCommandKind::adjust_sequences: {
        const std::string_view reason = cmd.reason.empty()
            ? std::string_view{"admin sequence adjust"} : std::string_view{cmd.reason};
        if (initiator_peer != nullptr) {
            if (initiator_peer->connection != Connection::disconnected)
                return Status{ErrorCode::not_ready};
            if (initiator_peer->driver) {
                const auto st = initiator_peer->driver->adjust_sequences(
                    cmd.next_inbound, cmd.next_outbound, reason);
                if (st.ok() && initiator_peer->session) {
                    initiator_peer->session->next_inbound_seq.store(
                        initiator_peer->driver->next_inbound_seq(), std::memory_order_relaxed);
                    initiator_peer->session->next_outbound_seq.store(
                        initiator_peer->driver->next_outbound_seq(), std::memory_order_relaxed);
                }
                return st;
            }
            SessionConfig cfg{};
            std::shared_ptr<SessionControl> ctrl;
            if (const auto st = apply_offline_session_config(cmd.session_name, cfg, ctrl); !st.ok()) return st;
            auto opened = SessionDriver::create(std::move(cfg));
            if (!opened.ok()) return opened.status();
            const auto st = opened.value().adjust_sequences(cmd.next_inbound, cmd.next_outbound, reason);
            if (st.ok() && ctrl) {
                ctrl->next_inbound_seq.store(opened.value().next_inbound_seq(), std::memory_order_relaxed);
                ctrl->next_outbound_seq.store(opened.value().next_outbound_seq(), std::memory_order_relaxed);
            }
            return st;
        }
        if (target_acceptor->active != nullptr && !target_acceptor->active->closed)
            return Status{ErrorCode::not_ready};
        SessionConfig cfg{};
        std::shared_ptr<SessionControl> ctrl;
        if (const auto st = apply_offline_session_config(cmd.session_name, cfg, ctrl); !st.ok()) return st;
        auto opened = SessionDriver::create(std::move(cfg));
        if (!opened.ok()) return opened.status();
        const auto st = opened.value().adjust_sequences(cmd.next_inbound, cmd.next_outbound, reason);
        if (st.ok() && ctrl) {
            ctrl->next_inbound_seq.store(opened.value().next_inbound_seq(), std::memory_order_relaxed);
            ctrl->next_outbound_seq.store(opened.value().next_outbound_seq(), std::memory_order_relaxed);
        }
        return st;
    }
    case AdminCommandKind::add_initiator:
    case AdminCommandKind::add_acceptor:
    case AdminCommandKind::remove_session:
    case AdminCommandKind::register_remote_route:
    case AdminCommandKind::unregister_remote_route:
        break;
    }
    return Status{ErrorCode::invalid_value};
}
void EngineRuntime::Impl::drain_admin_commands(std::uint64_t now) noexcept {
    std::vector<AdminCommand> batch;
    {
        std::lock_guard lock(admin_mutex);
        if (admin_commands.empty()) {
            has_admin_commands.store(false, std::memory_order_release);
            return;
        }
        batch.swap(admin_commands);
        has_admin_commands.store(false, std::memory_order_release);
    }
    for (auto& cmd : batch) {
        std::optional<SessionHandle> handle{};
        const auto st = execute_admin_command(cmd, now, cmd.reply ? &handle : nullptr);
        if (cmd.reply) {
            {
                std::lock_guard rlock(cmd.reply->mutex);
                cmd.reply->status = st;
                cmd.reply->handle = std::move(handle);
                cmd.reply->done = true;
            }
            cmd.reply->cv.notify_all();
        } else if (!st.ok() && cmd.kind != AdminCommandKind::unregister_remote_route) {
            report_error(cmd.session_name, st);
        }
    }
}
void EngineRuntime::Impl::register_session_telemetry(
    const std::shared_ptr<SessionControl>& control) noexcept {
    if (!telemetry || !control || !control->sender || control->telemetry_slot != nullptr) return;
    control->telemetry_owner = telemetry;
    control->telemetry_slot = telemetry->register_session(
        control->name, control->sender->local_comp_id, control->sender->remote_comp_id);
}

void EngineRuntime::Impl::retire_session_telemetry(
    const std::shared_ptr<SessionControl>& control) noexcept {
    if (!control || control->telemetry_slot == nullptr) return;
    if (control->telemetry_owner) {
        control->telemetry_owner->retire_session(control->telemetry_slot);
    } else if (telemetry) {
        telemetry->retire_session(control->telemetry_slot);
    }
}

void EngineRuntime::Impl::drain_deferred_inline_admin(std::uint64_t now) noexcept {
    if (inline_callback_depth != 0 || deferred_inline_admin.empty()) return;
    std::vector<AdminCommand> batch;
    batch.swap(deferred_inline_admin);
    for (auto& cmd : batch) {
        const auto st = execute_admin_command(cmd, now, nullptr);
        if (!st.ok()) report_error(cmd.session_name, st);
    }
}

Status EngineRuntime::Impl::submit_sync_admin(AdminCommand cmd,
                                       std::optional<SessionHandle>* out_handle) noexcept {
    try {
        if (std::this_thread::get_id() == owner_thread) {
            if (inline_callback_depth == 0) {
                return execute_admin_command(cmd, monotonic_ms(), out_handle);
            }
            // Reentrant call from inside an Inline reactor callback on owner_thread:
            // never mutate reactor containers or destroy SessionDriver while its call stack
            // is still active. Defer lifecycle teardown/control operations to the post-callback
            // safe point, and reject synchronous structural additions that cannot safely run in-stack.
            switch (cmd.kind) {
            case AdminCommandKind::remove_session: {
                std::shared_ptr<SessionControl> target;
                {
                    std::lock_guard lock(sessions_mutex);
                    for (const auto& s : sessions) {
                        if (s && s->name == cmd.session_name && !s->removed.load(std::memory_order_acquire)) {
                            target = s;
                            break;
                        }
                    }
                }
                if (!target) return Status{ErrorCode::invalid_value};
                target->removed.store(true, std::memory_order_release);
                target->pending_completion.reset();
                if (target->sender) target->sender->mark_stopped();
                retire_session_telemetry(target);
                deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            }
            case AdminCommandKind::activate_session:
            case AdminCommandKind::deactivate_session: {
                std::shared_ptr<SessionControl> target;
                {
                    std::lock_guard lock(sessions_mutex);
                    for (const auto& s : sessions) {
                        if (s && s->name == cmd.session_name && !s->removed.load(std::memory_order_acquire)) {
                            target = s;
                            break;
                        }
                    }
                }
                if (!target) return Status{ErrorCode::invalid_value};
                target->deactivated.store(cmd.kind == AdminCommandKind::deactivate_session,
                                          std::memory_order_release);
                deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            }
            case AdminCommandKind::logout:
            case AdminCommandKind::reconnect:
            case AdminCommandKind::sequence_reset: {
                deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            }
            case AdminCommandKind::add_initiator:
            case AdminCommandKind::add_acceptor:
            case AdminCommandKind::register_remote_route:
            case AdminCommandKind::unregister_remote_route:
            case AdminCommandKind::adjust_sequences:
                return Status{ErrorCode::not_ready};
            }
            return Status{ErrorCode::not_ready};
        }
        auto reply = std::make_shared<AdminReply>();
        cmd.reply = reply;
        {
            std::lock_guard lock(admin_mutex);
            if (life->load(std::memory_order_acquire) != EngineLife::running)
                return Status{ErrorCode::engine_stopped};
            admin_commands.push_back(std::move(cmd));
            has_admin_commands.store(true, std::memory_order_release);
        }
        wake();
        std::unique_lock rlock(reply->mutex);
        reply->cv.wait(rlock, [&] { return reply->done; });
        if (out_handle != nullptr && reply->handle) {
            out_handle->emplace(std::move(*reply->handle));
        }
        return reply->status;
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::Impl::submit_async_admin(AdminCommand cmd) noexcept {
    try {
        if (detail::tls_inline_callback_impl == this) {
            switch (cmd.kind) {
            case AdminCommandKind::remove_session: {
                std::shared_ptr<SessionControl> target;
                {
                    std::lock_guard lock(sessions_mutex);
                    for (const auto& s : sessions) {
                        if (s && s->name == cmd.session_name && !s->removed.load(std::memory_order_acquire)) {
                            target = s;
                            break;
                        }
                    }
                }
                if (!target) return Status{ErrorCode::invalid_value};
                target->removed.store(true, std::memory_order_release);
                target->pending_completion.reset();
                if (target->sender) target->sender->mark_stopped();
                retire_session_telemetry(target);
                deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            }
            case AdminCommandKind::activate_session:
            case AdminCommandKind::deactivate_session: {
                std::shared_ptr<SessionControl> target;
                {
                    std::lock_guard lock(sessions_mutex);
                    for (const auto& s : sessions) {
                        if (s && s->name == cmd.session_name && !s->removed.load(std::memory_order_acquire)) {
                            target = s;
                            break;
                        }
                    }
                }
                if (!target) return Status{ErrorCode::invalid_value};
                target->deactivated.store(cmd.kind == AdminCommandKind::deactivate_session,
                                          std::memory_order_release);
                deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            }
            case AdminCommandKind::unregister_remote_route:
            case AdminCommandKind::logout:
            case AdminCommandKind::reconnect:
            case AdminCommandKind::sequence_reset:
                deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            case AdminCommandKind::add_initiator:
            case AdminCommandKind::add_acceptor:
            case AdminCommandKind::register_remote_route:
            case AdminCommandKind::adjust_sequences:
                return Status{ErrorCode::not_ready};
            }
            return Status{ErrorCode::not_ready};
        }
        cmd.reply.reset();
        {
            std::lock_guard lock(admin_mutex);
            if (life->load(std::memory_order_acquire) != EngineLife::running)
                return Status{ErrorCode::engine_stopped};
            admin_commands.push_back(std::move(cmd));
            has_admin_commands.store(true, std::memory_order_release);
        }
        wake();
        return Status::success();
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

EngineRuntime::EngineRuntime(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
EngineRuntime::~EngineRuntime() = default;

Result<std::unique_ptr<EngineRuntime>> EngineRuntime::create(EngineConfig config,
    bool queued, const SchemaDescriptor* schema, WireHints wire_hints) noexcept {
    try {
        auto impl = std::make_unique<Impl>(std::move(config), queued, schema, wire_hints);
        if (!impl->io_backend_status.ok()) return impl->io_backend_status;
        if (impl->wake_fd < 0 || !impl->io_backend) return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(errno)};
        auto runtime = std::unique_ptr<EngineRuntime>(new EngineRuntime(std::move(impl)));
        return runtime;
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::on_message(EngineMessageCallback callback) noexcept {
    if (!impl_ || impl_->has_run.load(std::memory_order_acquire)) return {ErrorCode::invalid_config};
    if (!callback) return {ErrorCode::invalid_config};
    if (impl_->message_callback) return {ErrorCode::duplicate_field};
    if (!impl_->ignored_messages.empty()) return {ErrorCode::duplicate_field};
    try { impl_->message_callback = std::move(callback); }
    catch (...) { return {ErrorCode::capacity_exceeded}; }
    return Status::success();
}

Status EngineRuntime::on_typed_message(std::string_view msg_type,
    EngineMessageCallback callback) noexcept {
    if (!impl_ || impl_->has_run.load(std::memory_order_acquire) || impl_->schema == nullptr ||
        !callback || msg_type.empty() || !detail::is_valid_text(msg_type) || msg_type.size() > 32)
        return {ErrorCode::invalid_config};
    if (impl_->schema->find_message(msg_type) == nullptr) return {ErrorCode::schema_mismatch, tag::msg_type};
    for (const auto& current : impl_->typed_handlers)
        if (current.msg_type == msg_type) return {ErrorCode::duplicate_field, tag::msg_type};
    for (const auto& current : impl_->ignored_messages)
        if (current.msg_type == msg_type) return {ErrorCode::duplicate_field, tag::msg_type};
    try {
        impl_->typed_handlers.push_back(RegisteredMessageHandler{std::string{msg_type}, std::move(callback)});
        return Status::success();
    } catch (...) { return {ErrorCode::capacity_exceeded}; }
}

Status EngineRuntime::ignore_message(std::string_view msg_type,
    std::string_view reason) noexcept {
    if (!impl_ || impl_->has_run.load(std::memory_order_acquire) ||
        msg_type.empty() || msg_type.size() > 32 || !detail::is_valid_text(msg_type) ||
        reason.empty() || !detail::is_valid_text(reason)) return {ErrorCode::invalid_config};
    if (impl_->schema == nullptr && impl_->message_callback)
        return {ErrorCode::duplicate_field, tag::msg_type};
    if (impl_->schema != nullptr && impl_->schema->find_message(msg_type) == nullptr)
        return {ErrorCode::schema_mismatch, tag::msg_type};
    for (const auto& current : impl_->typed_handlers)
        if (current.msg_type == msg_type) return {ErrorCode::duplicate_field, tag::msg_type};
    for (const auto& current : impl_->ignored_messages)
        if (current.msg_type == msg_type) return {ErrorCode::duplicate_field, tag::msg_type};
    try {
        impl_->ignored_messages.push_back(IgnoredMessageType{std::string{msg_type}, std::string{reason}});
        return Status::success();
    } catch (...) { return {ErrorCode::capacity_exceeded}; }
}

Status EngineRuntime::on_session_active(EngineActiveCallback callback) noexcept {
    if (!impl_ || impl_->has_run.load(std::memory_order_acquire)) return {ErrorCode::invalid_config};
    if (!callback) return {ErrorCode::invalid_config};
    if (impl_->active_callback) return {ErrorCode::duplicate_field};
    try { impl_->active_callback = std::move(callback); }
    catch (...) { return {ErrorCode::capacity_exceeded}; }
    return Status::success();
}

Status EngineRuntime::on_error(EngineErrorCallback callback) noexcept {
    if (!impl_ || impl_->has_run.load(std::memory_order_acquire)) return {ErrorCode::invalid_config};
    if (!callback) return {ErrorCode::invalid_config};
    if (impl_->error_callback) return {ErrorCode::duplicate_field};
    try { impl_->error_callback = std::move(callback); }
    catch (...) { return {ErrorCode::capacity_exceeded}; }
    return Status::success();
}

Result<SessionHandle> EngineRuntime::add_initiator(InitiatorConfig config) noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    const auto wait_if_starting = [&]() noexcept -> EngineLife {
        auto cur = impl_->life->load(std::memory_order_acquire);
        while (cur == EngineLife::configured && impl_->has_run.load(std::memory_order_acquire) &&
               !impl_->stopping.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            cur = impl_->life->load(std::memory_order_acquire);
        }
        return cur;
    };
    const auto current_life = wait_if_starting();
    if (!impl_->has_run.load(std::memory_order_acquire)) {
        return impl_->add_initiator_impl(std::move(config), false);
    }
    if (current_life != EngineLife::running) return Status{ErrorCode::engine_stopped};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::add_initiator;
        cmd.session_name = config.name;
        cmd.initiator_config = std::move(config);
        std::optional<SessionHandle> handle{};
        const auto st = impl_->submit_sync_admin(std::move(cmd), &handle);
        if (!st.ok()) return st;
        if (!handle) return Status{ErrorCode::io_error};
        return std::move(*handle);
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Result<ListenerHandle> EngineRuntime::add_listener(ListenerConfig config) noexcept {
    if (!impl_ || impl_->has_run.load(std::memory_order_acquire) ||
        !plain_identifier(config.name, 128) || !is_numeric_host(config.endpoint.host, true) ||
        (!config.socket_options.local_bind_ip.empty() &&
         !is_numeric_host(config.socket_options.local_bind_ip, true)) ||
        config.backlog == 0 || config.backlog > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        impl_->listeners.size() >= impl_->config.max_sessions)
        return Status{ErrorCode::invalid_config};
    if (config.tls.enabled && impl_->io_backend && impl_->io_backend->uses_custom_transport())
        return Status{ErrorCode::unsupported};
    for (const auto& listener : impl_->listeners)
        if (listener.config.name == config.name) return Status{ErrorCode::invalid_config};
    Impl::AcceptFilterState compiled_filter{};
    if (const auto st = Impl::compile_accept_filter(config.accept_filter, compiled_filter); !st.ok())
        return st;
    try {
        const auto name = config.name;
        Impl::Listener listener;
        listener.config = std::move(config);
        listener.filter = std::move(compiled_filter);
        impl_->listeners.push_back(std::move(listener));
        return ListenerHandle{name};
    } catch (...) { return Status{ErrorCode::capacity_exceeded}; }
}

Result<ListenerHandle> EngineRuntime::add_handoff_listener(ListenerConfig config) noexcept {
    if (!impl_ || impl_->has_run.load(std::memory_order_acquire) ||
        !plain_identifier(config.name, 128) || !is_numeric_host(config.endpoint.host, true) ||
        (!config.socket_options.local_bind_ip.empty() &&
         !is_numeric_host(config.socket_options.local_bind_ip, true)) ||
        config.backlog == 0 || config.backlog > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        impl_->listeners.size() >= impl_->config.max_sessions)
        return Status{ErrorCode::invalid_config};
    if (config.tls.enabled && impl_->io_backend && impl_->io_backend->uses_custom_transport())
        return Status{ErrorCode::unsupported};
    for (const auto& listener : impl_->listeners)
        if (listener.config.name == config.name) return Status{ErrorCode::invalid_config};
    Impl::AcceptFilterState compiled_filter{};
    if (const auto st = Impl::compile_accept_filter(config.accept_filter, compiled_filter); !st.ok())
        return st;
    try {
        const auto name = config.name;
        Impl::Listener listener;
        listener.config = std::move(config);
        listener.handoff_only = true;
        listener.filter = std::move(compiled_filter);
        impl_->listeners.push_back(std::move(listener));
        return ListenerHandle{name};
    } catch (...) { return Status{ErrorCode::capacity_exceeded}; }
}

Status EngineRuntime::register_remote_acceptor_route(std::string_view listener_name,
    FixVersion version, std::string_view local_comp_id, std::string_view remote_comp_id,
    EngineRuntime* target_shard, bool verify_checksum, WireHints route_wire_hints) noexcept {
    if (!impl_ || target_shard == nullptr) return Status{ErrorCode::invalid_config};
    try {
        std::vector<LengthDataPair> pairs(route_wire_hints.length_data_pairs.begin(),
            route_wire_hints.length_data_pairs.end());
        Impl::RemoteRoute route{
            no_index, version, std::string{local_comp_id}, std::string{remote_comp_id},
            target_shard, verify_checksum, std::move(pairs)};
        if (!impl_->has_run.load(std::memory_order_acquire)) {
            return impl_->register_remote_route_impl(listener_name, std::move(route));
        }
        auto cur_life = impl_->life->load(std::memory_order_acquire);
        while (cur_life == EngineLife::configured && impl_->has_run.load(std::memory_order_acquire) &&
               !impl_->stopping.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            cur_life = impl_->life->load(std::memory_order_acquire);
        }
        if (cur_life != EngineLife::running)
            return Status{ErrorCode::engine_stopped};
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::register_remote_route;
        cmd.route_listener_name = std::string{listener_name};
        cmd.remote_route = std::move(route);
        return impl_->submit_sync_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::unregister_remote_acceptor_route(std::string_view listener_name,
    FixVersion version, std::string_view local_comp_id, std::string_view remote_comp_id) noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    try {
        if (!impl_->has_run.load(std::memory_order_acquire)) {
            return impl_->unregister_remote_route_impl(listener_name, version, local_comp_id, remote_comp_id);
        }
        auto cur_life = impl_->life->load(std::memory_order_acquire);
        while (cur_life == EngineLife::configured && impl_->has_run.load(std::memory_order_acquire) &&
               !impl_->stopping.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            cur_life = impl_->life->load(std::memory_order_acquire);
        }
        if (cur_life != EngineLife::running)
            return Status{ErrorCode::engine_stopped};
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::unregister_remote_route;
        cmd.route_listener_name = std::string{listener_name};
        cmd.remote_route.version = version;
        cmd.remote_route.local_comp_id = std::string{local_comp_id};
        cmd.remote_route.remote_comp_id = std::string{remote_comp_id};
        return impl_->submit_sync_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

bool EngineRuntime::in_inline_callback() const noexcept {
    return impl_ != nullptr && detail::tls_inline_callback_impl == impl_.get();
}

Status EngineRuntime::unregister_remote_acceptor_route_async(std::string_view listener_name,
    FixVersion version, std::string_view local_comp_id, std::string_view remote_comp_id) noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    try {
        if (!impl_->has_run.load(std::memory_order_acquire)) {
            return impl_->unregister_remote_route_impl(listener_name, version, local_comp_id, remote_comp_id);
        }
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::unregister_remote_route;
        cmd.route_listener_name = std::string{listener_name};
        cmd.remote_route.version = version;
        cmd.remote_route.local_comp_id = std::string{local_comp_id};
        cmd.remote_route.remote_comp_id = std::string{remote_comp_id};
        return impl_->submit_async_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::remove_session_async(std::string_view session_name) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    if (!impl_->has_run.load(std::memory_order_acquire)) {
        return impl_->remove_session_impl(session_name, monotonic_ms(), false);
    }
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::remove_session;
        cmd.session_name = std::string{session_name};
        return impl_->submit_async_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::activate_session_async(std::string_view session_name) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::activate_session;
        cmd.session_name = std::string{session_name};
        return impl_->submit_async_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::deactivate_session_async(std::string_view session_name,
    std::string_view reason) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::deactivate_session;
        cmd.session_name = std::string{session_name};
        cmd.reason = std::string{reason};
        return impl_->submit_async_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::request_sequence_reset_async(std::string_view session_name,
    std::string_view reason) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::sequence_reset;
        cmd.session_name = std::string{session_name};
        cmd.reason = std::string{reason};
        return impl_->submit_async_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Result<SessionHandle> EngineRuntime::add_acceptor(AcceptorConfig config) noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    const auto wait_if_starting = [&]() noexcept -> EngineLife {
        auto cur = impl_->life->load(std::memory_order_acquire);
        while (cur == EngineLife::configured && impl_->has_run.load(std::memory_order_acquire) &&
               !impl_->stopping.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            cur = impl_->life->load(std::memory_order_acquire);
        }
        return cur;
    };
    const auto current_life = wait_if_starting();
    if (!impl_->has_run.load(std::memory_order_acquire)) {
        return impl_->add_acceptor_impl(std::move(config), false);
    }
    if (current_life != EngineLife::running) return Status{ErrorCode::engine_stopped};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::add_acceptor;
        cmd.session_name = config.name;
        cmd.acceptor_config = std::move(config);
        std::optional<SessionHandle> handle{};
        const auto st = impl_->submit_sync_admin(std::move(cmd), &handle);
        if (!st.ok()) return st;
        if (!handle) return Status{ErrorCode::io_error};
        return std::move(*handle);
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::remove_session(std::string_view session_name) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    if (!impl_->has_run.load(std::memory_order_acquire)) {
        return impl_->remove_session_impl(session_name, monotonic_ms(), false);
    }
    auto cur_life = impl_->life->load(std::memory_order_acquire);
    while (cur_life == EngineLife::configured && impl_->has_run.load(std::memory_order_acquire) &&
           !impl_->stopping.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        cur_life = impl_->life->load(std::memory_order_acquire);
    }
    if (cur_life != EngineLife::running)
        return Status{ErrorCode::engine_stopped};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::remove_session;
        cmd.session_name = std::string{session_name};
        return impl_->submit_sync_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::activate_session(std::string_view session_name) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    const auto current_life = impl_->life->load(std::memory_order_acquire);
    if (!impl_->has_run.load(std::memory_order_acquire) || current_life == EngineLife::configured) {
        std::lock_guard lock(impl_->sessions_mutex);
        for (const auto& s : impl_->sessions) {
            if (s && s->name == session_name) {
                s->deactivated.store(false, std::memory_order_release);
                return Status::success();
            }
        }
        return Status{ErrorCode::invalid_value};
    }
    if (current_life != EngineLife::running) return Status{ErrorCode::engine_stopped};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::activate_session;
        cmd.session_name = std::string{session_name};
        return impl_->submit_sync_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::deactivate_session(std::string_view session_name,
    std::string_view reason) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    if (reason.size() > max_admin_reason_bytes || (!reason.empty() && !detail::is_valid_text(reason)))
        return Status{ErrorCode::invalid_value, tag::text};
    const auto current_life = impl_->life->load(std::memory_order_acquire);
    if (!impl_->has_run.load(std::memory_order_acquire) || current_life == EngineLife::configured) {
        std::lock_guard lock(impl_->sessions_mutex);
        for (const auto& s : impl_->sessions) {
            if (s && s->name == session_name) {
                s->deactivated.store(true, std::memory_order_release);
                return Status::success();
            }
        }
        return Status{ErrorCode::invalid_value};
    }
    if (current_life != EngineLife::running) return Status{ErrorCode::engine_stopped};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::deactivate_session;
        cmd.session_name = std::string{session_name};
        cmd.reason = std::string{reason};
        return impl_->submit_sync_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::validate() const noexcept {
    if (!impl_) return {ErrorCode::invalid_config};
    const auto status = impl_->validate_config();
    if (!status.ok()) return status;
    if (impl_->schema != nullptr) {
        if (impl_->schema->messages.empty()) return {ErrorCode::schema_mismatch};
        for (const auto& handler : impl_->typed_handlers)
            if (impl_->schema->find_message(handler.msg_type) == nullptr)
                return {ErrorCode::schema_mismatch, tag::msg_type};
        for (const auto& ignored : impl_->ignored_messages)
            if (impl_->schema->find_message(ignored.msg_type) == nullptr || ignored.reason.empty())
                return {ErrorCode::schema_mismatch, tag::msg_type};
    }
    if (!impl_->initiators.empty() && impl_->initiators.size() > impl_->config.max_sessions)
        return {ErrorCode::invalid_config};
    for (const auto& acceptor : impl_->acceptors)
        if (acceptor.listener_index >= impl_->listeners.size()) return {ErrorCode::invalid_config};
    return Status::success();
}

Status EngineRuntime::start() noexcept {
    if (!impl_) return {ErrorCode::invalid_config};
    const auto checked = validate();
    if (!checked.ok()) return checked;
    bool expected = false;
    if (!impl_->has_run.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return {ErrorCode::invalid_config};
    impl_->owner_thread = std::this_thread::get_id();
    if (impl_->config.cpu_core >= 0) {
        if (const auto pin = pin_current_thread(impl_->config.cpu_core); !pin.ok()) {
            impl_->final_status = pin;
            impl_->iteration_finished = true;
            return poll_once();
        }
    }
    for (const auto& session : impl_->sessions)
        if (session && session->sender) session->sender->freeze_producer_lanes();
    try {
        std::sort(impl_->typed_handlers.begin(), impl_->typed_handlers.end(),
            [](const auto& left, const auto& right) { return left.msg_type < right.msg_type; });
        std::sort(impl_->ignored_messages.begin(), impl_->ignored_messages.end(),
            [](const auto& left, const auto& right) { return left.msg_type < right.msg_type; });
        const auto status = impl_->initialize_run();
        if (status.ok()) {
            impl_->life->store(EngineLife::running, std::memory_order_seq_cst);
            if (impl_->stopping.load(std::memory_order_seq_cst)) {
                auto expected = EngineLife::running;
                (void)impl_->life->compare_exchange_strong(expected, EngineLife::stopping,
                    std::memory_order_seq_cst);
            }
            return status;
        }
        impl_->final_status = status;
    } catch (...) { impl_->final_status = {ErrorCode::capacity_exceeded}; }
    impl_->iteration_finished = true;
    return poll_once();
}

Status EngineRuntime::poll_once(std::uint32_t max_wait_ms) noexcept {
    if (!impl_ || !impl_->has_run.load(std::memory_order_acquire)) return {ErrorCode::not_ready};
    if (impl_->owner_thread != std::this_thread::get_id()) return {ErrorCode::wrong_thread};
    if (impl_->life->load(std::memory_order_acquire) == EngineLife::stopped) return impl_->final_status;
    if (!impl_->iteration_finished) {
        try {
            impl_->final_status = impl_->owner_iteration(std::min(max_wait_ms, 1000U));
            impl_->publish_snapshots();
            if (!impl_->final_status.ok()) impl_->iteration_finished = true;
        } catch (...) {
            impl_->iteration_finished = true;
            impl_->final_status = {ErrorCode::capacity_exceeded};
        }
    }
    if (!impl_->iteration_finished) return Status::success();
    if (!impl_->final_status.ok() && !impl_->observer_failed) {
        const auto& shutdown = impl_->shutdown_status;
        const bool already_reported = !shutdown.ok() &&
            shutdown.code == impl_->final_status.code && shutdown.tag == impl_->final_status.tag &&
            shutdown.offset == impl_->final_status.offset;
        if (!already_reported) impl_->report_error({}, impl_->final_status);
    }
    impl_->life->store(EngineLife::stopping, std::memory_order_release);
    impl_->fail_pending_admin_commands(Status{ErrorCode::engine_stopped});
    impl_->stop_workers();
    impl_->discard_stopped_worker_state();
    impl_->publish_snapshots();
    impl_->close_all();
    for (auto& session : impl_->sessions) if (session && session->sender) session->sender->mark_stopped();
    impl_->stop_diagnostics();
    if (impl_->diagnostic_failure.load(std::memory_order_acquire))
        impl_->final_status = {ErrorCode::callback_failed};
    impl_->life->store(EngineLife::stopped, std::memory_order_release);
    return impl_->final_status;
}

Status EngineRuntime::run() noexcept {
    const auto status = start();
    if (!status.ok()) return status;
    while (running()) {
        const auto polled = poll_once(1000);
        if (!polled.ok()) return polled;
    }
    return impl_->final_status;
}

bool EngineRuntime::running() const noexcept {
    if (!impl_) return false;
    const auto life = impl_->life->load(std::memory_order_acquire);
    return life == EngineLife::running || life == EngineLife::stopping;
}

Result<SessionSnapshot> EngineRuntime::snapshot(std::string_view name) const noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    try {
        std::lock_guard lock(impl_->sessions_mutex);
        for (const auto& session : impl_->sessions)
            if (session && session->name == name && !session->removed.load(std::memory_order_acquire)) {
            SessionSnapshot result;
            result.name = session->name;
            result.state = session->state.load(std::memory_order_acquire);
            result.generation = session->generation.load(std::memory_order_acquire);
            result.last_error = {session->last_error.load(std::memory_order_acquire),
                session->last_error_tag.load(std::memory_order_relaxed),
                session->last_error_offset.load(std::memory_order_relaxed)};
            result.next_inbound_seq = session->next_inbound_seq.load(std::memory_order_relaxed);
            result.next_outbound_seq = session->next_outbound_seq.load(std::memory_order_relaxed);
            result.received_frames = session->received_frames.load(std::memory_order_relaxed);
            result.received_bytes = session->received_bytes.load(std::memory_order_relaxed);
            result.written_bytes = session->written_bytes.load(std::memory_order_relaxed);
            result.business_deliveries = session->business_deliveries.load(std::memory_order_relaxed);
            result.pending_messages = session->pending_messages.load(std::memory_order_relaxed);
            result.pending_bytes = session->pending_bytes.load(std::memory_order_relaxed);
            result.pending_inbound_messages = session->pending_inbound_messages.load(std::memory_order_relaxed);
            result.pending_inbound_bytes = session->pending_inbound_bytes.load(std::memory_order_relaxed);
            result.read_paused = session->read_paused.load(std::memory_order_relaxed);
            result.active_endpoint_index = session->active_endpoint_index.load(std::memory_order_acquire);
            result.unexpected_fields = session->unexpected_fields.load(std::memory_order_relaxed);
            result.deactivated = session->deactivated.load(std::memory_order_acquire);
            return result;
        }
        return Status{ErrorCode::invalid_value};
    } catch (...) { return Status{ErrorCode::capacity_exceeded}; }
}

std::uint64_t EngineRuntime::dropped_diagnostics() const noexcept {
    return impl_ ? impl_->diagnostics_dropped.load(std::memory_order_relaxed) : 0;
}

void EngineRuntime::request_stop() noexcept {
    if (!impl_) return;
    impl_->stopping.store(true, std::memory_order_seq_cst);
    auto expected = EngineLife::running;
    (void)impl_->life->compare_exchange_strong(expected, EngineLife::stopping,
        std::memory_order_seq_cst);
    impl_->wake();
}

Status EngineRuntime::request_logout(std::string_view session_name,
    std::string_view reason) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    if (reason.size() > max_admin_reason_bytes || (!reason.empty() && !detail::is_valid_text(reason)))
        return Status{ErrorCode::invalid_value, tag::text};
    const auto current_life = impl_->life->load(std::memory_order_acquire);
    if (current_life != EngineLife::running) return Status{ErrorCode::not_ready};
    bool found = false;
    {
        std::lock_guard lock(impl_->sessions_mutex);
        for (const auto& s : impl_->sessions) {
            if (s && s->name == session_name) { found = true; break; }
        }
    }
    if (!found) return Status{ErrorCode::invalid_value};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::logout;
        cmd.session_name = std::string{session_name};
        cmd.reason = std::string{reason};
        if (std::this_thread::get_id() == impl_->owner_thread) {
            if (impl_->inline_callback_depth > 0) {
                impl_->deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            }
            return impl_->execute_admin_command(cmd, monotonic_ms());
        }
        {
            std::lock_guard lock(impl_->admin_mutex);
            impl_->admin_commands.push_back(std::move(cmd));
            impl_->has_admin_commands.store(true, std::memory_order_release);
        }
        impl_->wake();
        return Status::success();
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::request_reconnect(std::string_view session_name) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    const auto current_life = impl_->life->load(std::memory_order_acquire);
    if (current_life != EngineLife::running) return Status{ErrorCode::not_ready};
    bool found = false;
    {
        std::lock_guard lock(impl_->sessions_mutex);
        for (const auto& s : impl_->sessions) {
            if (s && s->name == session_name) { found = true; break; }
        }
    }
    if (!found) return Status{ErrorCode::invalid_value};
    try {
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::reconnect;
        cmd.session_name = std::string{session_name};
        if (std::this_thread::get_id() == impl_->owner_thread) {
            if (impl_->inline_callback_depth > 0) {
                impl_->deferred_inline_admin.push_back(std::move(cmd));
                return Status::success();
            }
            return impl_->execute_admin_command(cmd, monotonic_ms());
        }
        {
            std::lock_guard lock(impl_->admin_mutex);
            impl_->admin_commands.push_back(std::move(cmd));
            impl_->has_admin_commands.store(true, std::memory_order_release);
        }
        impl_->wake();
        return Status::success();
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::request_sequence_reset(std::string_view session_name,
    std::string_view reason) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    if (reason.empty() || reason.size() > max_admin_reason_bytes || !detail::is_valid_text(reason))
        return Status{ErrorCode::invalid_value, tag::text};
    const auto current_life = impl_->life->load(std::memory_order_acquire);
    try {
        if (current_life == EngineLife::configured) {
            bool found = false;
            bool allowed = false;
            std::shared_ptr<SessionControl> ctrl;
            for (std::size_t i = 0; i < impl_->initiators.size(); ++i) {
                if (impl_->initiators[i].name == session_name) {
                    found = true;
                    allowed = impl_->initiators[i].settings.allow_sequence_reset;
                    ctrl = impl_->initiator_sessions[i];
                    break;
                }
            }
            if (!found) {
                for (const auto& acc : impl_->acceptors) {
                    if (acc.config.name == session_name) {
                        found = true;
                        allowed = acc.config.settings.allow_sequence_reset;
                        ctrl = acc.session;
                        break;
                    }
                }
            }
            if (!found) return Status{ErrorCode::invalid_value};
            if (!allowed) return Status{ErrorCode::sequence_reset_denied, tag::reset_seq_num_flag};
            if (ctrl) {
                ctrl->prestart_admin_reset = true;
                ctrl->prestart_admin_reset_reason = std::string{reason};
            }
            return Status::success();
        }
        if (current_life != EngineLife::running) return Status{ErrorCode::engine_stopped};
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::sequence_reset;
        cmd.session_name = std::string{session_name};
        cmd.reason = std::string{reason};
        return impl_->submit_sync_admin(std::move(cmd));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Status EngineRuntime::adjust_sequences(std::string_view session_name,
    std::uint64_t next_inbound, std::uint64_t next_outbound,
    std::string_view reason) noexcept {
    if (!impl_ || session_name.empty()) return Status{ErrorCode::invalid_value};
    if (next_inbound == 0 || next_outbound == 0)
        return Status{ErrorCode::invalid_value, tag::msg_seq_num};
    if (reason.empty() || reason.size() > max_admin_reason_bytes || !detail::is_valid_text(reason))
        return Status{ErrorCode::invalid_value, tag::text};
    const auto current_life = impl_->life->load(std::memory_order_acquire);
    try {
        if (current_life == EngineLife::configured || current_life == EngineLife::stopped) {
            SessionConfig cfg{};
            std::shared_ptr<SessionControl> ctrl;
            if (const auto st = impl_->apply_offline_session_config(session_name, cfg, ctrl); !st.ok())
                return st;
            if (const auto dir_st = impl_->create_storage_directory(); !dir_st.ok()) return dir_st;
            auto opened = SessionDriver::create(std::move(cfg));
            if (!opened.ok()) return opened.status();
            const auto st = opened.value().adjust_sequences(next_inbound, next_outbound, reason);
            if (st.ok() && ctrl) {
                ctrl->next_inbound_seq.store(opened.value().next_inbound_seq(), std::memory_order_relaxed);
                ctrl->next_outbound_seq.store(opened.value().next_outbound_seq(), std::memory_order_relaxed);
            }
            return st;
        }
        if (current_life != EngineLife::running) return Status{ErrorCode::engine_stopped};
        bool found = false;
        {
            std::lock_guard lock(impl_->sessions_mutex);
            for (const auto& s : impl_->sessions) {
                if (s && s->name == session_name) { found = true; break; }
            }
        }
        if (!found) return Status{ErrorCode::invalid_value};
        Impl::AdminCommand cmd{};
        cmd.kind = Impl::AdminCommandKind::adjust_sequences;
        cmd.session_name = std::string{session_name};
        cmd.reason = std::string{reason};
        cmd.next_inbound = next_inbound;
        cmd.next_outbound = next_outbound;
        if (std::this_thread::get_id() == impl_->owner_thread) {
            if (impl_->inline_callback_depth > 0) return Status{ErrorCode::not_ready};
            return impl_->execute_admin_command(cmd, monotonic_ms());
        }
        auto reply = std::make_shared<Impl::AdminReply>();
        cmd.reply = reply;
        {
            std::lock_guard lock(impl_->admin_mutex);
            if (impl_->life->load(std::memory_order_acquire) != EngineLife::running)
                return Status{ErrorCode::engine_stopped};
            impl_->admin_commands.push_back(std::move(cmd));
            impl_->has_admin_commands.store(true, std::memory_order_release);
        }
        impl_->wake();
        std::unique_lock rlock(reply->mutex);
        reply->cv.wait(rlock, [&] { return reply->done; });
        return reply->status;
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Result<TcpEndpoint> EngineRuntime::listener_endpoint(std::string_view name) const noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    try {
        std::lock_guard lock(impl_->endpoint_mutex);
        for (const auto& listener : impl_->listeners) {
            if (listener.config.name != name) continue;
            if (listener.published.port == 0) return Status{ErrorCode::need_more};
            return listener.published;
        }
        return Status{ErrorCode::invalid_config};
    } catch (...) {
        return Status{ErrorCode::io_error};
    }
}

} // namespace detail

std::string ErrorEvent::format() const {
    std::string result;
    if (!session_name.empty()) {
        result.append(session_name);
        result.append(": ");
    }
    result.append(status.message());
    if (status.tag != 0) {
        result.append(" (tag ");
        result.append(std::to_string(status.tag));
        result.push_back(')');
    }
    if (status.offset != 0) {
        result.append(status.code == ErrorCode::io_error ? " (system error " : " at byte ");
        result.append(std::to_string(status.offset));
        if (status.code == ErrorCode::io_error) result.push_back(')');
    }
    return result;
}

} // namespace nimblefix
