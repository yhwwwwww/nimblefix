#include "sender_shared_state.hpp"

namespace nimblefix::detail {

std::uint64_t monotonic_ms() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count());
}

Result<std::shared_ptr<ProducerLaneSharedState>> SenderSharedState::create_producer_lane(
    ProducerLaneConfig requested, std::string_view expected_schema_fingerprint) noexcept {
    try {
        std::lock_guard lock(mutex);
        const auto current_life = life ? life->load(std::memory_order_acquire) : EngineLife::stopped;
        if (current_life == EngineLife::stopping || current_life == EngineLife::stopped || stopped.load())
            return Status{ErrorCode::engine_stopped};
        if (current_life != EngineLife::configured || producer_lanes_frozen)
            return Status{ErrorCode::invalid_config};
        if (!fingerprint_matches(expected_schema_fingerprint))
            return Status{ErrorCode::schema_mismatch};
        if (requested.capacity_messages == 0 || requested.capacity_bytes == 0 ||
            requested.receipt_capacity == 0 || requested.capacity_bytes > max_producer_lane_bytes ||
            requested.capacity_bytes > std::numeric_limits<std::size_t>::max() -
                (alignof(std::max_align_t) - 1))
            return Status{ErrorCode::invalid_config};
        if (producer_lanes.size() >= max_producer_lanes) return Status{ErrorCode::capacity_exceeded};
        auto lane = std::make_shared<ProducerLaneSharedState>(local_comp_id, remote_comp_id,
            schema_fingerprint, allow_flat_sender, requested, max_frame_bytes, life, wake_control, version,
            emit_last_processed, max_pending_age_ms);
        producer_lanes.push_back(lane);
        return lane;
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Result<std::shared_ptr<ProducerLaneSharedState>> create_producer_lane(
    const std::shared_ptr<SenderSharedState>& state, ProducerLaneConfig config,
    std::string_view schema_fingerprint) noexcept {
    return state ? state->create_producer_lane(config, schema_fingerprint)
        : Result<std::shared_ptr<ProducerLaneSharedState>>{Status{ErrorCode::engine_stopped}};
}

Result<SendReceipt> enqueue_producer_lane_message(
    const std::shared_ptr<ProducerLaneSharedState>& state, MessageView message,
    std::string_view schema_fingerprint) noexcept {
    return state ? state->enqueue(message, schema_fingerprint)
        : Result<SendReceipt>{Status{ErrorCode::engine_stopped}};
}

Result<SendReceipt> query_producer_lane_receipt(
    const std::shared_ptr<ProducerLaneSharedState>& state, std::uint64_t id) noexcept {
    return state ? state->query(id) : Result<SendReceipt>{Status{ErrorCode::engine_stopped}};
}

bool producer_lane_can_send(const std::shared_ptr<ProducerLaneSharedState>& state,
    std::string_view schema_fingerprint) noexcept {
    return state && state->fingerprint_matches(schema_fingerprint) && state->can_enqueue();
}

bool producer_lane_stopped(const std::shared_ptr<ProducerLaneSharedState>& state) noexcept {
    return !state || state->life_stopped();
}

Result<SendReceipt> enqueue_sender_message(const std::shared_ptr<SenderSharedState>& state,
    MessageView message, std::string_view schema_fingerprint) noexcept {
    return state ? state->enqueue(message, 0, 0, false, 0, schema_fingerprint)
        : Result<SendReceipt>{Status{ErrorCode::engine_stopped}};
}

Result<SendReceipt> enqueue_dependent_sender_message(
    const std::shared_ptr<SenderSharedState>& state, MessageView message,
    DeliveryInfo delivery, std::size_t ordinal) noexcept {
    return state ? state->enqueue(message, delivery.record_id, ordinal,
        delivery.is_recovery, 0, state->schema_fingerprint)
        : Result<SendReceipt>{Status{ErrorCode::engine_stopped}};
}

Result<SendReceipt> query_sender_receipt(const std::shared_ptr<SenderSharedState>& state,
    std::uint64_t id) noexcept {
    return state ? state->query(id) : Result<SendReceipt>{Status{ErrorCode::engine_stopped}};
}

bool sender_can_send(const std::shared_ptr<SenderSharedState>& state,
    std::string_view schema_fingerprint) noexcept {
    return state && state->fingerprint_matches(schema_fingerprint) && state->can_enqueue();
}

bool sender_stopped(const std::shared_ptr<SenderSharedState>& state) noexcept {
    if (!state || state->stopped.load(std::memory_order_acquire) || !state->life) return true;
    const auto current_life = state->life->load(std::memory_order_acquire);
    return current_life == EngineLife::stopping || current_life == EngineLife::stopped;
}

Status enqueue_sender_logout(const std::shared_ptr<SenderSharedState>& state,
    std::string_view reason) noexcept {
    return state ? state->request_logout(reason) : Status{ErrorCode::engine_stopped};
}


} // namespace nimblefix::detail
