#pragma once

#include <nimblefix/engine.hpp>
#include <nimblefix/sender.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

namespace nimblefix::detail {

enum class EngineLife : std::uint8_t { configured, running, stopping, stopped };

constexpr std::size_t align_up(std::size_t value, std::size_t alignment) noexcept {
    return (value + alignment - 1) / alignment * alignment;
}

std::uint64_t monotonic_ms() noexcept;

[[nodiscard]] constexpr std::uint64_t pending_deadline(std::uint64_t accepted_ms,
    std::uint32_t age_limit_ms) noexcept {
    if (age_limit_ms == 0) return 0;
    return accepted_ms > std::numeric_limits<std::uint64_t>::max() - age_limit_ms
        ? std::numeric_limits<std::uint64_t>::max()
        : accepted_ms + age_limit_ms;
}

[[nodiscard]] constexpr bool pending_expired(std::uint64_t accepted_ms,
    std::uint64_t now_ms, std::uint32_t age_limit_ms) noexcept {
    return age_limit_ms != 0 && now_ms >= accepted_ms &&
        now_ms - accepted_ms >= age_limit_ms;
}

constexpr std::size_t maximum_msg_type_size = 32;

class WakeControl {
public:
    explicit WakeControl(int fd) noexcept : fd_(fd) {}

    void set_sleeping(bool value) noexcept {
        if (value) sleeping_.store(true, std::memory_order_seq_cst);
        else sleeping_.store(false, std::memory_order_release);
    }

    [[nodiscard]] bool consume_wake_pending() noexcept {
        return wake_pending_.exchange(false, std::memory_order_acq_rel);
    }

    void wake() noexcept {
        wake_pending_.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!sleeping_.load(std::memory_order_acquire)) return;
        constexpr std::uint64_t closed = std::uint64_t{1} << 63U;
        gate_.fetch_add(1, std::memory_order_acq_rel);
        if ((gate_.load(std::memory_order_acquire) & closed) != 0) {
            gate_.fetch_sub(1, std::memory_order_release);
            return;
        }
        const auto fd = fd_.load(std::memory_order_acquire);
        if (fd < 0) {
            gate_.fetch_sub(1, std::memory_order_release);
            return;
        }
        const std::uint64_t one = 1;
        ssize_t written{};
        do { written = ::write(fd, &one, sizeof(one)); } while (written < 0 && errno == EINTR);
        (void)written;
        gate_.fetch_sub(1, std::memory_order_release);
    }

    void close() noexcept {
        constexpr std::uint64_t closed = std::uint64_t{1} << 63U;
        constexpr std::uint64_t active_mask = ~closed;
        sleeping_.store(false, std::memory_order_release);
        gate_.fetch_or(closed, std::memory_order_acq_rel);
        while ((gate_.load(std::memory_order_acquire) & active_mask) != 0)
            std::this_thread::yield();
        const auto fd = fd_.exchange(-1, std::memory_order_acq_rel);
        if (fd >= 0) ::close(fd);
    }

private:
    std::atomic<std::uint64_t> gate_{0};
    std::atomic<int> fd_{-1};
    alignas(64) std::atomic<bool> sleeping_{false};
    alignas(64) std::atomic<bool> wake_pending_{false};
};

struct OwnedMessageHeader {
    std::size_t field_count{};
    std::size_t value_byte_count{};
    std::size_t required_count{};
    std::size_t msg_type_size{};
    std::size_t slots_offset{};
    std::size_t values_offset{};
    std::size_t plan_offset{};
    std::size_t map_offset{};
    std::size_t presence_offset{};
    std::size_t required_offset{};
    std::size_t msg_type_offset{};
    std::size_t total_size{};
    Status status{};
    EnumValueValidator enum_value_allowed{};
    bool has_slot_map{};
    bool has_presence{};
    bool prebuilt_body{};
};

struct OwnedMessageLayout {
    OwnedMessageHeader header{};
};

struct SenderReceiptSlot {
    SendReceipt value{};
    std::uint64_t driver_receipt_id{};
    bool occupied{};
    bool tracked{};
};

struct SenderCommandSlot {
    std::uint64_t id{};
    std::uint64_t reservation_begin{};
    std::size_t reservation_size{};
    std::size_t payload_offset{};
    std::size_t payload_size{};
    RecordId dependency{};
    std::size_t dependency_ordinal{};
    std::uint64_t generation{};
    bool recovery{};
    std::uint64_t accepted_ms{};
};

struct ProducerLaneCommandSlot {
    std::uint64_t id{};
    std::uint64_t reservation_begin{};
    std::size_t reservation_size{};
    std::size_t payload_offset{};
    std::size_t payload_size{};
    std::uint64_t accepted_ms{};
};

struct ProducerLaneReceiptSlot {
    std::atomic<std::uint64_t> version{0};
    std::atomic<std::uint64_t> id{0};
    std::atomic<std::uint64_t> driver_receipt_id{0};
    std::atomic<std::uint64_t> msg_seq_num{0};
    std::atomic<int> state{static_cast<int>(ReceiptState::expired)};
    std::atomic<int> code{static_cast<int>(ErrorCode::receipt_expired)};
    std::atomic<int> tag{0};
    std::atomic<std::size_t> offset{0};
};

struct SenderCommandView {
    std::uint64_t id{};
    RecordId dependency{};
    std::size_t dependency_ordinal{};
    bool recovery{};
    MessageView message{};
};

[[nodiscard]] inline bool session_admin_type(std::string_view type) noexcept {
    return msg_type::is_session_admin(type);
}

[[nodiscard]] inline bool add_size(std::size_t left, std::size_t right,
    std::size_t& result) noexcept {
    if (right > std::numeric_limits<std::size_t>::max() - left) return false;
    result = left + right;
    return true;
}

[[nodiscard]] inline bool add_array_size(std::size_t& cursor, std::size_t count,
    std::size_t element_size) noexcept {
    if (count != 0 && element_size > std::numeric_limits<std::size_t>::max() / count)
        return false;
    return add_size(cursor, count * element_size, cursor);
}

[[nodiscard]] inline bool aligned_cursor(std::size_t& cursor, std::size_t alignment) noexcept {
    if (cursor > std::numeric_limits<std::size_t>::max() - (alignment - 1)) return false;
    cursor = align_up(cursor, alignment);
    return true;
}

[[nodiscard]] inline bool message_storage_size(const MessageView& message, std::size_t& size) noexcept {
    std::size_t cursor = sizeof(OwnedMessageHeader);
    if (!aligned_cursor(cursor, alignof(SlotValue)) ||
        !add_array_size(cursor, message.field_count, sizeof(SlotValue)) ||
        !add_size(cursor, message.value_byte_count, cursor) ||
        !aligned_cursor(cursor, alignof(PlanField)) ||
        !add_array_size(cursor, message.field_count, sizeof(PlanField)) ||
        !aligned_cursor(cursor, alignof(std::uint32_t)) ||
        (message.slot_map != nullptr && !add_array_size(cursor, message.field_count,
            sizeof(std::uint32_t))) ||
        (message.presence_bits != nullptr &&
            !add_array_size(cursor, (message.field_count + 7) / 8, sizeof(std::uint8_t))) ||
        !aligned_cursor(cursor, alignof(std::uint32_t)) ||
        !add_array_size(cursor, message.required_tag_count, sizeof(std::uint32_t)) ||
        !add_size(cursor, message.msg_type.size(), cursor))
        return false;

    if (!aligned_cursor(cursor, alignof(std::max_align_t))) return false;
    size = cursor;
    return true;
}

[[nodiscard]] inline OwnedMessageHeader make_owned_header(const MessageView& message,
    std::size_t total_size) noexcept {
    OwnedMessageHeader header{};
    header.field_count = message.field_count;
    header.value_byte_count = message.value_byte_count;
    header.required_count = message.required_tag_count;
    header.msg_type_size = message.msg_type.size();
    header.status = message.status;
    header.enum_value_allowed = message.enum_value_allowed;
    header.has_slot_map = message.slot_map != nullptr;
    header.has_presence = message.presence_bits != nullptr;
    header.prebuilt_body = message.prebuilt_body;
    header.slots_offset = align_up(sizeof(OwnedMessageHeader), alignof(SlotValue));
    header.values_offset = header.slots_offset + message.field_count * sizeof(SlotValue);
    header.plan_offset = align_up(header.values_offset + message.value_byte_count, alignof(PlanField));
    header.map_offset = align_up(header.plan_offset + message.field_count * sizeof(PlanField),
        alignof(std::uint32_t));
    header.presence_offset = header.map_offset +
        (header.has_slot_map ? message.field_count * sizeof(std::uint32_t) : 0);
    header.required_offset = align_up(header.presence_offset +
        (header.has_presence ? (message.field_count + 7) / 8 : 0), alignof(std::uint32_t));
    header.msg_type_offset = header.required_offset + message.required_tag_count * sizeof(std::uint32_t);
    header.total_size = total_size;
    return header;
}

[[nodiscard]] inline Result<OwnedMessageLayout> measure_owned_message(const MessageView& message,
    std::size_t max_frame_bytes, std::string_view local_comp_id,
    std::string_view remote_comp_id, FixVersion version, bool emit_last_processed) noexcept {
    if (!message.status.ok()) return message.status;
    if (message.msg_type.size() > maximum_msg_type_size || session_admin_type(message.msg_type))
        return Status{ErrorCode::managed_field, tag::msg_type};
    bool size_verified = false;
    if (message.prebuilt_body && message.field_count == 0 &&
        !message.msg_type.empty()) {
        // O(1) upper bound for stream-encoded body: 8/9/35/49/56/34/52/369/10 overhead <= 128 B + comp_ids.
        const std::size_t upper = 128U + local_comp_id.size() + remote_comp_id.size() +
            message.msg_type.size() + message.value_byte_count;
        if (upper <= max_frame_bytes) size_verified = true;
    }
    if (!size_verified) {
        const auto timestamp = std::string_view{"99991231-23:59:59.999"};
        SessionHeader header{local_comp_id, remote_comp_id,
            std::numeric_limits<std::uint64_t>::max(), timestamp, false, {}, version};
        if (emit_last_processed) header.last_msg_seq_num_processed = std::numeric_limits<std::uint64_t>::max();
        const auto wire_size = measure_fix(message, header);
        if (!wire_size.ok()) return wire_size.status();
        if (wire_size.value() > max_frame_bytes) return Status{ErrorCode::too_large};
    }
    std::size_t payload_size{};
    if (!message_storage_size(message, payload_size)) return Status{ErrorCode::too_large};
    OwnedMessageLayout result{};
    result.header = make_owned_header(message, payload_size);
    return result;
}

[[nodiscard]] inline MessageView view_owned_message(std::span<char> bytes) noexcept {
    OwnedMessageHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    auto* base = bytes.data();
    return MessageView{
        header.field_count == 0 ? nullptr : reinterpret_cast<const SlotValue*>(base + header.slots_offset),
        header.value_byte_count == 0 ? nullptr : base + header.values_offset,
        header.value_byte_count,
        header.field_count == 0 ? nullptr : reinterpret_cast<const PlanField*>(base + header.plan_offset),
        header.has_slot_map && header.field_count != 0
            ? reinterpret_cast<const std::uint32_t*>(base + header.map_offset) : nullptr,
        header.field_count,
        header.has_presence && header.field_count != 0
            ? reinterpret_cast<const std::uint8_t*>(base + header.presence_offset) : nullptr,
        {base + header.msg_type_offset, header.msg_type_size}, header.status,
        header.required_count == 0
            ? nullptr : reinterpret_cast<const std::uint32_t*>(base + header.required_offset),
        header.required_count, header.enum_value_allowed,
        header.prebuilt_body,
        header.prebuilt_body,
        false,
        header.prebuilt_body};
}

inline void copy_owned_message(std::span<char> destination, const MessageView& source) noexcept {
    std::size_t total_size{};
    (void)message_storage_size(source, total_size);
    const auto header = make_owned_header(source, total_size);
    std::memcpy(destination.data(), &header, sizeof(header));
    auto* base = destination.data();
    if (header.field_count != 0) {
        std::memcpy(base + header.slots_offset, source.slots,
            header.field_count * sizeof(SlotValue));
        std::memcpy(base + header.plan_offset, source.plan,
            header.field_count * sizeof(PlanField));
    }
    if (header.value_byte_count != 0)
        std::memcpy(base + header.values_offset, source.value_bytes, header.value_byte_count);
    if (header.has_slot_map && header.field_count != 0)
        std::memcpy(base + header.map_offset, source.slot_map,
            header.field_count * sizeof(std::uint32_t));
    if (header.has_presence && header.field_count != 0)
        std::memcpy(base + header.presence_offset, source.presence_bits,
            (header.field_count + 7) / 8);
    if (header.required_count != 0)
        std::memcpy(base + header.required_offset, source.required_tags,
            header.required_count * sizeof(std::uint32_t));
    if (header.msg_type_size != 0)
        std::memcpy(base + header.msg_type_offset, source.msg_type.data(), header.msg_type_size);
}

class ProducerLaneSharedState {
public:
    ProducerLaneSharedState(std::string requested_local, std::string requested_remote,
        std::string requested_schema_fingerprint, bool requested_allow_flat_sender,
        ProducerLaneConfig requested_config,
        std::size_t requested_max_frame,
        std::shared_ptr<std::atomic<EngineLife>> requested_life,
        std::shared_ptr<WakeControl> requested_wake, FixVersion requested_version,
        bool requested_last_processed, std::uint32_t requested_max_pending_age_ms)
        : local_comp_id(std::move(requested_local)),
          remote_comp_id(std::move(requested_remote)),
          schema_fingerprint(std::move(requested_schema_fingerprint)),
          allow_flat_sender(requested_allow_flat_sender),
          slots(requested_config.capacity_messages),
          arena(align_up(requested_config.capacity_bytes, alignof(std::max_align_t))),
          receipts(requested_config.receipt_capacity), pending_indices(requested_config.receipt_capacity), max_frame_bytes(requested_max_frame),
          life(std::move(requested_life)), wake_control(std::move(requested_wake)),
          version(requested_version), emit_last_processed(requested_last_processed),
          max_pending_age_ms(requested_max_pending_age_ms) {}

    std::string local_comp_id;
    std::string remote_comp_id;
    std::string schema_fingerprint;
    bool allow_flat_sender{false};

    [[nodiscard]] bool fingerprint_matches(std::string_view expected) const noexcept {
        return expected == schema_fingerprint || (allow_flat_sender && expected.empty());
    }
    std::vector<ProducerLaneCommandSlot> slots;
    std::vector<char> arena;
    std::vector<ProducerLaneReceiptSlot> receipts;
    std::vector<std::size_t> pending_indices;
    std::size_t max_frame_bytes{};
    std::shared_ptr<std::atomic<EngineLife>> life;
    std::shared_ptr<WakeControl> wake_control;
    FixVersion version{FixVersion::fix44};
    bool emit_last_processed{};
    std::uint32_t max_pending_age_ms{};
    std::atomic<bool> active{false};
    std::atomic<bool> stopped{false};
    std::atomic<bool> blocked{false};
    std::atomic<std::uint64_t> producer_token{0};
    std::atomic<std::uint64_t> admission_gate{0};
    std::atomic<std::uint64_t> head{0};
    std::atomic<std::uint64_t> tail{0};
    std::atomic<std::uint64_t> byte_read{0};
    std::uint64_t byte_write{};
    std::atomic<std::uint64_t> next_id{1};
    std::size_t pending_driver_receipts{};

    [[nodiscard]] bool enter_send() noexcept {
        constexpr auto stop_bit = std::uint64_t{1} << 63U;
        auto value = admission_gate.load(std::memory_order_acquire);
        while ((value & stop_bit) == 0) {
            if (admission_gate.compare_exchange_weak(value, value + 1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) return true;
        }
        return false;
    }

    void leave_send() noexcept {
        admission_gate.fetch_sub(1, std::memory_order_release);
    }

    [[nodiscard]] bool life_stopped() const noexcept {
        const auto current = life ? life->load(std::memory_order_acquire) : EngineLife::stopped;
        return stopped.load(std::memory_order_acquire) || current == EngineLife::stopping ||
            current == EngineLife::stopped;
    }

    [[nodiscard]] bool producer_thread_ok() const noexcept {
        const auto current = current_producer_token();
        const auto owner = producer_token.load(std::memory_order_acquire);
        return owner == 0 || owner == current;
    }

    [[nodiscard]] Result<SendReceipt> enqueue(MessageView message,
        std::string_view expected_schema_fingerprint) noexcept {
        if (life_stopped()) return Status{ErrorCode::engine_stopped};
        if (!fingerprint_matches(expected_schema_fingerprint))
            return Status{ErrorCode::schema_mismatch};
        if (!producer_thread_ok()) return Status{ErrorCode::wrong_thread};
        if (!active.load(std::memory_order_acquire)) return Status{ErrorCode::not_ready};

        const auto measured = measure_owned_message(message, max_frame_bytes,
            local_comp_id, remote_comp_id, version, emit_last_processed);
        if (!measured.ok()) return measured.status();
        const auto payload_size = measured.value().header.total_size;
        if (slots.empty() || arena.empty() || receipts.empty() || payload_size > arena.size())
            return Status{ErrorCode::queue_full};

        if (!enter_send()) return Status{ErrorCode::engine_stopped};
        struct SendGuard {
            ProducerLaneSharedState& state;
            ~SendGuard() { state.leave_send(); }
        } guard{*this};
        if (life_stopped()) return Status{ErrorCode::engine_stopped};
        if (!producer_thread_ok()) return Status{ErrorCode::wrong_thread};
        if (!active.load(std::memory_order_acquire)) return Status{ErrorCode::not_ready};

        std::uint64_t expected_owner = 0;
        const auto current_owner = current_producer_token();
        if (!producer_token.compare_exchange_strong(expected_owner, current_owner,
                std::memory_order_acq_rel, std::memory_order_acquire) &&
            expected_owner != current_owner)
            return Status{ErrorCode::wrong_thread};

        const auto producer_head = head.load(std::memory_order_acquire);
        const auto producer_tail = tail.load(std::memory_order_relaxed);
        if (producer_tail < producer_head || producer_tail - producer_head >= slots.size() ||
            producer_tail == std::numeric_limits<std::uint64_t>::max())
            return Status{ErrorCode::queue_full};

        if (byte_write > std::numeric_limits<std::uint64_t>::max() / 2 &&
            producer_head == producer_tail) {
            byte_write = 0;
            byte_read.store(0, std::memory_order_relaxed);
        }
        const auto capacity = arena.size();
        std::size_t offset = static_cast<std::size_t>(byte_write % capacity);
        std::size_t padding = 0;
        if (payload_size > capacity - offset) {
            padding = capacity - offset;
            offset = 0;
        }
        const auto consumed = byte_read.load(std::memory_order_acquire);
        if (byte_write < consumed || byte_write - consumed > capacity)
            return Status{ErrorCode::queue_full};
        const auto used = static_cast<std::size_t>(byte_write - consumed);
        if (padding > capacity - used || payload_size > capacity - used - padding)
            return Status{ErrorCode::queue_full};
        const auto reserved = padding + payload_size;
        if (reserved > std::numeric_limits<std::uint64_t>::max() - byte_write)
            return Status{ErrorCode::queue_full};

        const auto id = next_id.load(std::memory_order_relaxed);
        if (id == 0 || id == std::numeric_limits<std::uint64_t>::max())
            return Status{ErrorCode::receipt_expired};
        auto& receipt = receipts[static_cast<std::size_t>(id % receipts.size())];
        const auto old_receipt = read_receipt(receipt);
        if (old_receipt.id != 0 && old_receipt.value.state != ReceiptState::written &&
            old_receipt.value.state != ReceiptState::failed &&
            old_receipt.value.state != ReceiptState::expired)
            return Status{ErrorCode::queue_full};

        next_id.store(id + 1, std::memory_order_relaxed);
        (void)write_receipt(receipt,
            SendReceipt{id, 0, ReceiptState::accepted, Status::success()}, 0);
        const auto reservation_begin = byte_write;
        byte_write += reserved;
        const auto payload_position = static_cast<std::size_t>((reservation_begin + padding) % capacity);
        copy_owned_message(std::span<char>{arena.data() + payload_position, payload_size}, message);
        const auto accepted_ms = max_pending_age_ms != 0 ? monotonic_ms() : 0ULL;
        slots[static_cast<std::size_t>(producer_tail % slots.size())] = ProducerLaneCommandSlot{
            id, reservation_begin, reserved, payload_position, payload_size, accepted_ms};
        tail.store(producer_tail + 1, std::memory_order_release);
        if (wake_control) wake_control->wake();
        return SendReceipt{id, 0, ReceiptState::accepted, Status::success()};
    }

    [[nodiscard]] bool peek(ProducerLaneCommandSlot& command,
        std::span<char>, MessageView& message) noexcept {
        if (blocked.load(std::memory_order_acquire) ||
            !active.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire))
            return false;
        const auto consumer_head = head.load(std::memory_order_relaxed);
        const auto consumer_tail = tail.load(std::memory_order_acquire);
        if (consumer_head == consumer_tail || consumer_head > consumer_tail || slots.empty())
            return false;
        command = slots[static_cast<std::size_t>(consumer_head % slots.size())];
        if (command.payload_offset + command.payload_size > arena.size()) return false;
        // Zero-copy view directly over the SPSC arena slice owned until finish() advances byte_read.
        message = view_owned_message(std::span<char>{arena.data() + command.payload_offset, command.payload_size});
        return true;
    }

    [[nodiscard]] std::optional<ProducerLaneCommandSlot> expire_head(
        std::uint64_t now_ms) noexcept {
        if (max_pending_age_ms == 0) return {};
        const auto consumer_head = head.load(std::memory_order_relaxed);
        const auto consumer_tail = tail.load(std::memory_order_acquire);
        if (consumer_head == consumer_tail || consumer_head > consumer_tail || slots.empty())
            return {};
        const auto command = slots[static_cast<std::size_t>(consumer_head % slots.size())];
        if (!pending_expired(command.accepted_ms, now_ms, max_pending_age_ms)) return {};
        if (receipts.empty()) return {};
        auto& receipt = receipts[static_cast<std::size_t>(command.id % receipts.size())];
        (void)write_receipt(receipt, SendReceipt{command.id, 0, ReceiptState::expired,
            Status{ErrorCode::backlog_timeout}}, 0, command.id, ReceiptState::accepted);
        byte_read.store(command.reservation_begin + command.reservation_size,
            std::memory_order_release);
        head.store(consumer_head + 1, std::memory_order_release);
        return command;
    }

    [[nodiscard]] std::uint64_t next_expiry_deadline() const noexcept {
        if (max_pending_age_ms == 0) return 0;
        const auto consumer_head = head.load(std::memory_order_relaxed);
        const auto consumer_tail = tail.load(std::memory_order_acquire);
        if (consumer_head == consumer_tail || consumer_head > consumer_tail || slots.empty())
            return 0;
        return pending_deadline(
            slots[static_cast<std::size_t>(consumer_head % slots.size())].accepted_ms,
            max_pending_age_ms);
    }

    void finish(ProducerLaneCommandSlot command, Result<SendReceipt> result) noexcept {
        if (receipts.empty()) return;
        auto& receipt = receipts[static_cast<std::size_t>(command.id % receipts.size())];
        if (receipt.id.load(std::memory_order_acquire) == command.id) {
            if (result.ok()) {
                auto lane_receipt = result.value();
                lane_receipt.id = command.id;
                const bool updated = write_receipt(receipt, lane_receipt,
                    result.value().id, command.id);
                if (!updated) {
                    const auto consumer_head = head.load(std::memory_order_relaxed);
                    byte_read.store(command.reservation_begin + command.reservation_size,
                        std::memory_order_release);
                    head.store(consumer_head + 1, std::memory_order_release);
                    return;
                }
                if (lane_receipt.state != ReceiptState::written &&
                    lane_receipt.state != ReceiptState::failed &&
                    lane_receipt.state != ReceiptState::expired)
                    pending_indices[pending_driver_receipts++] = static_cast<std::size_t>(command.id % receipts.size());
            } else {
                const auto state = result.status().code == ErrorCode::receipt_expired ||
                    result.status().code == ErrorCode::backlog_timeout
                    ? ReceiptState::expired : ReceiptState::failed;
                (void)write_receipt(receipt,
                    SendReceipt{command.id, 0, state, result.status()}, 0, command.id);
            }
        }
        const auto consumer_head = head.load(std::memory_order_relaxed);
        byte_read.store(command.reservation_begin + command.reservation_size,
            std::memory_order_release);
        head.store(consumer_head + 1, std::memory_order_release);
    }

    void sync_receipts(const SessionDriver& driver) noexcept {
        std::size_t index = 0;
        while (index < pending_driver_receipts) {
            auto& receipt = receipts[pending_indices[index]];
            const auto snapshot = read_receipt(receipt);
            bool terminal = snapshot.id == 0 || snapshot.driver_receipt_id == 0 ||
                snapshot.value.state == ReceiptState::failed ||
                snapshot.value.state == ReceiptState::expired || snapshot.value.state == ReceiptState::written;
            if (!terminal) {
                const auto current = driver.receipt(snapshot.driver_receipt_id);
                if (current.ok()) {
                    auto value = current.value();
                    value.id = snapshot.id;
                    (void)write_receipt(receipt, value, snapshot.driver_receipt_id, snapshot.id);
                    terminal = value.state == ReceiptState::written || value.state == ReceiptState::failed ||
                        value.state == ReceiptState::expired;
                } else {
                    const auto state = current.status().code == ErrorCode::receipt_expired
                        ? ReceiptState::expired : ReceiptState::failed;
                    (void)write_receipt(receipt, SendReceipt{snapshot.id, snapshot.value.msg_seq_num,
                        state, current.status()}, 0, snapshot.id);
                    terminal = true;
                }
            }
            if (terminal) pending_indices[index] = pending_indices[--pending_driver_receipts];
            else ++index;
        }
    }

    [[nodiscard]] Result<SendReceipt> query(std::uint64_t id) const noexcept {
        if (id == 0 || receipts.empty()) return Status{ErrorCode::receipt_expired};
        const auto snapshot = read_receipt(receipts[static_cast<std::size_t>(id % receipts.size())]);
        if (snapshot.id != id) return Status{ErrorCode::receipt_expired};
        return snapshot.value;
    }

    void set_active(bool value) noexcept {
        active.store(value, std::memory_order_release);
        if (value) blocked.store(false, std::memory_order_release);
    }

    void block_commands() noexcept { blocked.store(true, std::memory_order_release); }
    void unblock_commands() noexcept { blocked.store(false, std::memory_order_release); }

    [[nodiscard]] bool has_commands() const noexcept {
        return tail.load(std::memory_order_acquire) != head.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool has_ready_commands() const noexcept {
        return !blocked.load(std::memory_order_acquire) && active.load(std::memory_order_acquire) &&
            !stopped.load(std::memory_order_acquire) && has_commands();
    }

    [[nodiscard]] bool can_enqueue() const noexcept {
        if (life_stopped() || !producer_thread_ok() || !active.load(std::memory_order_acquire) ||
            blocked.load(std::memory_order_acquire) || slots.empty() || arena.empty() || receipts.empty())
            return false;
        const auto producer_head = head.load(std::memory_order_acquire);
        const auto producer_tail = tail.load(std::memory_order_acquire);
        if (producer_tail < producer_head || producer_tail - producer_head >= slots.size()) return false;
        const auto id = next_id.load(std::memory_order_relaxed);
        if (id == 0 || id == std::numeric_limits<std::uint64_t>::max()) return false;
        const auto& receipt = receipts[static_cast<std::size_t>(id % receipts.size())];
        const auto old_receipt = read_receipt(receipt);
        return old_receipt.id == 0 || old_receipt.value.state == ReceiptState::written ||
            old_receipt.value.state == ReceiptState::failed ||
            old_receipt.value.state == ReceiptState::expired;
    }

    void stop() noexcept {
        constexpr auto stop_bit = std::uint64_t{1} << 63U;
        constexpr auto active_mask = ~stop_bit;
        admission_gate.fetch_or(stop_bit, std::memory_order_acq_rel);
        while ((admission_gate.load(std::memory_order_acquire) & active_mask) != 0)
            std::this_thread::yield();
        stopped.store(true, std::memory_order_release);
        active.store(false, std::memory_order_release);
        blocked.store(true, std::memory_order_release);
        for (auto& receipt : receipts) {
            const auto snapshot = read_receipt(receipt);
            if (snapshot.id != 0 && (snapshot.value.state == ReceiptState::accepted ||
                snapshot.value.state == ReceiptState::appended))
                (void)write_receipt(receipt, SendReceipt{snapshot.id,
                    snapshot.value.msg_seq_num,
                    ReceiptState::failed, Status{ErrorCode::engine_stopped}}, 0,
                    snapshot.id, snapshot.value.state);
        }
        const auto consumer_tail = tail.load(std::memory_order_acquire);
        const auto consumer_head = head.load(std::memory_order_relaxed);
        if (consumer_tail >= consumer_head) {
            if (consumer_tail != consumer_head) {
                const auto& last = slots[static_cast<std::size_t>((consumer_tail - 1) % slots.size())];
                byte_read.store(last.reservation_begin + last.reservation_size,
                    std::memory_order_release);
            }
            head.store(consumer_tail, std::memory_order_release);
        }
    }

private:
    struct ReceiptSnapshot {
        std::uint64_t id{};
        std::uint64_t driver_receipt_id{};
        SendReceipt value{};
    };

    [[nodiscard]] static std::uint64_t current_producer_token() noexcept {
        static std::atomic<std::uint64_t> next_token{1};
        static thread_local const std::uint64_t token =
            next_token.fetch_add(1, std::memory_order_relaxed);
        return token;
    }

    [[nodiscard]] static bool write_receipt(ProducerLaneReceiptSlot& slot,
        SendReceipt value, std::uint64_t driver_receipt_id,
        std::uint64_t expected_id = 0,
        ReceiptState expected_state = static_cast<ReceiptState>(-1)) noexcept {
        auto version = slot.version.load(std::memory_order_acquire);
        for (;;) {
            if ((version & 1U) != 0) {
                std::this_thread::yield();
                version = slot.version.load(std::memory_order_acquire);
                continue;
            }
            if (slot.version.compare_exchange_weak(version, version + 1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) break;
        }
        const auto old_id = slot.id.load(std::memory_order_relaxed);
        const auto old_state = static_cast<ReceiptState>(
            slot.state.load(std::memory_order_relaxed));
        if ((expected_id != 0 && old_id != expected_id) ||
            (expected_state != static_cast<ReceiptState>(-1) &&
                old_state != expected_state)) {
            slot.version.store(version + 2, std::memory_order_release);
            return false;
        }
        slot.id.store(value.id, std::memory_order_relaxed);
        slot.driver_receipt_id.store(driver_receipt_id, std::memory_order_relaxed);
        slot.msg_seq_num.store(value.msg_seq_num, std::memory_order_relaxed);
        slot.code.store(static_cast<int>(value.status.code), std::memory_order_relaxed);
        slot.tag.store(value.status.tag, std::memory_order_relaxed);
        slot.offset.store(value.status.offset, std::memory_order_relaxed);
        slot.state.store(static_cast<int>(value.state), std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        slot.version.store(version + 2, std::memory_order_release);
        return true;
    }

    [[nodiscard]] static ReceiptSnapshot read_receipt(
        const ProducerLaneReceiptSlot& slot) noexcept {
        for (;;) {
            const auto before = slot.version.load(std::memory_order_acquire);
            if ((before & 1U) != 0) continue;
            ReceiptSnapshot result;
            result.id = slot.id.load(std::memory_order_relaxed);
            result.driver_receipt_id = slot.driver_receipt_id.load(std::memory_order_relaxed);
            result.value.id = result.id;
            result.value.msg_seq_num = slot.msg_seq_num.load(std::memory_order_relaxed);
            result.value.state = static_cast<ReceiptState>(slot.state.load(std::memory_order_relaxed));
            result.value.status = Status{
                static_cast<ErrorCode>(slot.code.load(std::memory_order_relaxed)),
                slot.tag.load(std::memory_order_relaxed),
                slot.offset.load(std::memory_order_relaxed)};
            std::atomic_thread_fence(std::memory_order_acquire);
            const auto after = slot.version.load(std::memory_order_relaxed);
            if (before == after) return result;
        }
    }
};

class SenderSharedState {
public:
    SenderSharedState(std::string requested_name, std::string requested_local,
        std::string requested_remote, std::string requested_schema_fingerprint,
        bool requested_allow_flat_sender,
        std::size_t message_capacity,
        std::size_t byte_capacity, std::size_t receipt_capacity,
        std::size_t requested_max_frame,
        std::size_t requested_max_producer_lanes,
        std::shared_ptr<std::atomic<EngineLife>> requested_life,
        std::shared_ptr<WakeControl> requested_wake, FixVersion requested_version,
        bool requested_last_processed, std::uint32_t requested_max_pending_age_ms)
        : name(std::move(requested_name)), local_comp_id(std::move(requested_local)),
          remote_comp_id(std::move(requested_remote)),
          schema_fingerprint(std::move(requested_schema_fingerprint)),
          allow_flat_sender(requested_allow_flat_sender), slots(message_capacity),
          arena(align_up(byte_capacity, alignof(std::max_align_t))),
          receipts(receipt_capacity), pending_indices(receipt_capacity), max_frame_bytes(requested_max_frame),
          max_producer_lanes(requested_max_producer_lanes), max_producer_lane_bytes(byte_capacity),
          life(std::move(requested_life)), wake_control(std::move(requested_wake)),
          version(requested_version), emit_last_processed(requested_last_processed),
          max_pending_age_ms(requested_max_pending_age_ms) {
        producer_lanes.reserve(std::min<std::size_t>(max_producer_lanes, 64));
    }

    std::string name;
    std::string local_comp_id;
    std::string remote_comp_id;
    std::string schema_fingerprint;
    bool allow_flat_sender{false};

    [[nodiscard]] bool fingerprint_matches(std::string_view expected) const noexcept {
        return expected == schema_fingerprint || (allow_flat_sender && expected.empty());
    }
    std::vector<SenderCommandSlot> slots;
    std::vector<char> arena;
    std::vector<SenderReceiptSlot> receipts;
    std::vector<std::size_t> pending_indices;
    std::size_t pending_count{};
    std::size_t max_frame_bytes{};
    std::size_t max_producer_lanes{};
    std::size_t max_producer_lane_bytes{};
    std::vector<std::shared_ptr<ProducerLaneSharedState>> producer_lanes;
    std::size_t producer_lane_cursor{};
    bool producer_lanes_frozen{};
    std::shared_ptr<std::atomic<EngineLife>> life;
    std::shared_ptr<WakeControl> wake_control;
    FixVersion version{FixVersion::fix44};
    bool emit_last_processed{};
    std::uint32_t max_pending_age_ms{};
    mutable std::mutex mutex;
    std::atomic<bool> active{false};
    std::atomic<bool> stopped{false};
    std::atomic<std::size_t> pending_command_hint{0};
    std::atomic<std::uint64_t> oldest_deadline_hint{0};
    std::atomic<bool> pending_receipt_hint{false};
    std::atomic<bool> command_blocked_hint{false};
    std::atomic<bool> logout_requested_hint{false};
    std::uint64_t byte_write{};
    std::uint64_t byte_read{};
    std::uint64_t next_id{1};
    std::size_t head{};
    std::size_t count{};
    bool command_blocked{};
    std::array<char, 256> logout_reason{};
    std::size_t logout_reason_size{};
    bool logout_requested{};

    [[nodiscard]] Result<std::shared_ptr<ProducerLaneSharedState>> create_producer_lane(
        ProducerLaneConfig requested, std::string_view expected_schema_fingerprint) noexcept;

    void freeze_producer_lanes() noexcept {
        std::lock_guard lock(mutex);
        producer_lanes_frozen = true;
    }

    void set_active(bool value) noexcept {
        active.store(value, std::memory_order_release);
        std::lock_guard lock(mutex);
        command_blocked = false;
        command_blocked_hint.store(false, std::memory_order_release);
        if (!value) {
            logout_requested = false;
            logout_requested_hint.store(false, std::memory_order_release);
        }
        if (!producer_lanes.empty())
            for (const auto& lane : producer_lanes) if (lane) lane->set_active(value);
    }
    void mark_stopped() noexcept {
        active.store(false, std::memory_order_release);
        stopped.store(true, std::memory_order_release);
        {
            std::lock_guard lock(mutex);
            for (auto& slot : receipts) {
                if (!slot.occupied || (slot.value.state != ReceiptState::accepted &&
                    slot.value.state != ReceiptState::appended)) continue;
                slot.value.state = ReceiptState::failed;
                slot.value.status = Status{ErrorCode::engine_stopped};
            }
            for (auto& slot : receipts) slot.tracked = false;
            pending_count = 0;
            count = 0;
            pending_command_hint.store(0, std::memory_order_release);
            oldest_deadline_hint.store(0, std::memory_order_release);
            byte_read = byte_write;
            command_blocked = false;
            logout_requested = false;
            logout_requested_hint.store(false, std::memory_order_release);
        }
        pending_receipt_hint.store(false, std::memory_order_release);
        for (const auto& lane : producer_lanes) if (lane) lane->stop();
    }

    [[nodiscard]] Result<SendReceipt> enqueue(MessageView message,
        RecordId dependency = 0, std::size_t ordinal = 0, bool recovery = false,
        std::uint64_t generation = 0,
        std::string_view expected_schema_fingerprint = {}) noexcept {
        const auto current_life = life ? life->load(std::memory_order_acquire) : EngineLife::stopped;
        if (current_life == EngineLife::stopping || current_life == EngineLife::stopped ||
            stopped.load(std::memory_order_acquire)) return Status{ErrorCode::engine_stopped};
        if (!fingerprint_matches(expected_schema_fingerprint))
            return Status{ErrorCode::schema_mismatch};
        if (!active.load(std::memory_order_acquire)) return Status{ErrorCode::not_ready};
        auto measured = measure_owned_message(message, max_frame_bytes, local_comp_id, remote_comp_id, version, emit_last_processed);
        if (!measured.ok()) return measured.status();
        const auto layout = measured.value().header;
        if (layout.total_size > arena.size()) return Status{ErrorCode::queue_full};
        std::unique_lock lock(mutex);
        const auto locked_life = life ? life->load(std::memory_order_acquire) : EngineLife::stopped;
        if (locked_life == EngineLife::stopping || locked_life == EngineLife::stopped ||
            stopped.load(std::memory_order_acquire)) return Status{ErrorCode::engine_stopped};
        if (!fingerprint_matches(expected_schema_fingerprint))
            return Status{ErrorCode::schema_mismatch};
        if (!active.load(std::memory_order_acquire)) return Status{ErrorCode::not_ready};
        if (slots.empty() || receipts.empty() || arena.empty()) return Status{ErrorCode::invalid_config};
        if (count == slots.size()) return Status{ErrorCode::queue_full};
        if (count == 0) byte_read = byte_write = 0;
        if (byte_read == byte_write && byte_write > (std::numeric_limits<std::uint64_t>::max() / 2))
            byte_read = byte_write = 0;
        const auto capacity = arena.size();
        std::size_t offset = static_cast<std::size_t>(byte_write % capacity);
        std::size_t padding = 0;
        if (layout.total_size > capacity - offset) {
            padding = capacity - offset;
            offset = 0;
        }
        const auto used = static_cast<std::size_t>(byte_write - byte_read);
        if (padding > capacity - used || layout.total_size > capacity - used - padding)
            return Status{ErrorCode::queue_full};
        const auto reserved = padding + layout.total_size;
        if (reserved > std::numeric_limits<std::uint64_t>::max() - byte_write)
            return Status{ErrorCode::queue_full};
        const auto id = next_id;
        if (id == 0 || id == std::numeric_limits<std::uint64_t>::max())
            return Status{ErrorCode::receipt_expired};
        auto& receipt = receipts[static_cast<std::size_t>(id % receipts.size())];
        if (receipt.occupied && receipt.value.state == ReceiptState::accepted)
            return Status{ErrorCode::queue_full};
        ++next_id;
        receipt.value = SendReceipt{id, 0, ReceiptState::accepted, Status::success()};
        receipt.driver_receipt_id = 0;
        receipt.occupied = true;
        const auto reservation_begin = byte_write;
        byte_write += reserved;
        const auto payload_position = static_cast<std::size_t>((reservation_begin + padding) % capacity);
        auto payload = std::span<char>{arena.data() + payload_position, layout.total_size};
        copy_owned_message(payload, message);
        const auto tail = (head + count) % slots.size();
        const auto accepted_ms = monotonic_ms();
        slots[tail] = SenderCommandSlot{id, reservation_begin, reserved,
            payload_position, layout.total_size, dependency, ordinal, generation, recovery,
            accepted_ms};
        const bool was_empty = count == 0;
        ++count;
        pending_command_hint.store(count, std::memory_order_release);
        if (was_empty) oldest_deadline_hint.store(
            pending_deadline(accepted_ms, max_pending_age_ms), std::memory_order_release);
        const auto accepted = receipt.value;
        lock.unlock();
        if (wake_control) wake_control->wake();
        return accepted;
    }

    [[nodiscard]] Status request_logout(std::string_view reason) noexcept {
        if (stopped.load(std::memory_order_acquire)) return {ErrorCode::engine_stopped};
        if (reason.size() > logout_reason.size() || !detail::is_valid_text(reason))
            return {ErrorCode::invalid_value, 58};
        {
            std::lock_guard lock(mutex);
            if (!active.load(std::memory_order_acquire)) return {ErrorCode::not_ready};
            if (logout_requested) return {ErrorCode::not_ready};
            std::copy(reason.begin(), reason.end(), logout_reason.begin());
            logout_reason_size = reason.size();
            logout_requested = true;
            logout_requested_hint.store(true, std::memory_order_release);
        }
        if (wake_control) wake_control->wake();
        return Status::success();
    }

    [[nodiscard]] std::optional<std::size_t> take_logout(std::span<char> output) noexcept {
        if (!logout_requested_hint.load(std::memory_order_acquire) ||
            pending_command_hint.load(std::memory_order_acquire) != 0) return {};
        if (!producer_lanes.empty())
            for (const auto& lane : producer_lanes)
                if (lane && lane->has_commands()) return {};
        std::lock_guard lock(mutex);
        if (!logout_requested || count != 0 || output.size() < logout_reason_size) return {};
        if (!producer_lanes.empty())
            for (const auto& lane : producer_lanes)
                if (lane && lane->has_commands()) return {};
        std::copy_n(logout_reason.data(), logout_reason_size, output.data());
        logout_requested = false;
        logout_requested_hint.store(false, std::memory_order_release);
        return logout_reason_size;
    }

    [[nodiscard]] Result<SendReceipt> query(std::uint64_t id) const noexcept {
        if (id == 0 || receipts.empty()) return Status{ErrorCode::receipt_expired};
        std::lock_guard lock(mutex);
        const auto& slot = receipts[static_cast<std::size_t>(id % receipts.size())];
        if (!slot.occupied || slot.value.id != id) return Status{ErrorCode::receipt_expired};
        return slot.value;
    }

    void complete(std::uint64_t id, Result<SendReceipt> result) noexcept {
        std::lock_guard lock(mutex);
        auto& slot = receipts[static_cast<std::size_t>(id % receipts.size())];
        if (!slot.occupied || slot.value.id != id) return;
        if (!result.ok()) {
            slot.value.state = result.status().code == ErrorCode::receipt_expired ||
                result.status().code == ErrorCode::backlog_timeout
                ? ReceiptState::expired : ReceiptState::failed;
            slot.value.status = result.status();
            slot.driver_receipt_id = 0;
            return;
        }
        slot.driver_receipt_id = result.value().id;
        slot.value.msg_seq_num = result.value().msg_seq_num;
        slot.value.state = result.value().state;
        slot.value.status = result.value().status;
        if (slot.value.state == ReceiptState::failed || slot.value.state == ReceiptState::expired)
            slot.driver_receipt_id = 0;
        if (slot.value.state != ReceiptState::failed && slot.value.state != ReceiptState::expired &&
            slot.value.state != ReceiptState::written) {
            if (!slot.tracked) {
                pending_indices[pending_count++] = static_cast<std::size_t>(id % receipts.size());
                slot.tracked = true;
            }
            pending_receipt_hint.store(true, std::memory_order_release);
        }
    }

    void sync_driver_receipt(std::uint64_t id, Result<SendReceipt> result) noexcept {
        std::lock_guard lock(mutex);
        auto& slot = receipts[static_cast<std::size_t>(id % receipts.size())];
        if (!slot.occupied || slot.value.id != id || slot.driver_receipt_id == 0) return;
        if (!result.ok()) {
            if (result.status().code == ErrorCode::receipt_expired) {
                slot.value.state = ReceiptState::expired;
            } else {
                slot.value.state = ReceiptState::failed;
            }
            slot.value.status = result.status();
            return;
        }
        slot.value.msg_seq_num = result.value().msg_seq_num;
        slot.value.state = result.value().state;
        slot.value.status = result.value().status;
    }

    void sync_receipts(const SessionDriver& driver) noexcept {
        if (!pending_receipt_hint.load(std::memory_order_acquire)) return;
        std::lock_guard lock(mutex);
        std::size_t index = 0;
        while (index < pending_count) {
            auto& slot = receipts[pending_indices[index]];
            bool terminal = !slot.occupied || slot.driver_receipt_id == 0 ||
                slot.value.state == ReceiptState::failed || slot.value.state == ReceiptState::expired ||
                slot.value.state == ReceiptState::written;
            if (!terminal) {
                const auto current = driver.receipt(slot.driver_receipt_id);
                if (!current.ok()) {
                    slot.value.state = ReceiptState::expired;
                    slot.value.status = current.status();
                } else {
                    slot.value.msg_seq_num = current.value().msg_seq_num;
                    slot.value.state = current.value().state;
                    slot.value.status = current.value().status;
                }
                terminal = slot.value.state == ReceiptState::failed ||
                    slot.value.state == ReceiptState::expired || slot.value.state == ReceiptState::written;
            }
            if (terminal) {
                slot.tracked = false;
                pending_indices[index] = pending_indices[--pending_count];
            } else ++index;
        }
        pending_receipt_hint.store(pending_count != 0, std::memory_order_release);
    }

    [[nodiscard]] bool has_commands() const noexcept {
        if (pending_command_hint.load(std::memory_order_acquire) != 0) {
            std::lock_guard lock(mutex);
            if (count != 0) return true;
        }
        if (!producer_lanes.empty())
            for (const auto& lane : producer_lanes)
                if (lane && lane->has_commands()) return true;
        return false;
    }

    [[nodiscard]] bool has_ready_commands() const noexcept {
        if (pending_command_hint.load(std::memory_order_acquire) != 0) {
            std::lock_guard lock(mutex);
            if (count != 0 && !command_blocked && active.load(std::memory_order_acquire)) return true;
        }
        if (producer_lanes.empty()) return false;
        if (active.load(std::memory_order_acquire))
            for (const auto& lane : producer_lanes)
                if (lane && lane->has_ready_commands()) return true;
        return false;
    }

    [[nodiscard]] bool is_active() const noexcept {
        return active.load(std::memory_order_acquire);
    }

    void block_commands() noexcept {
        std::lock_guard lock(mutex);
        command_blocked = true;
        command_blocked_hint.store(true, std::memory_order_release);
        if (!producer_lanes.empty())
            for (const auto& lane : producer_lanes) if (lane) lane->block_commands();
    }

    void unblock_commands() noexcept {
        if (!command_blocked_hint.load(std::memory_order_acquire)) return;
        std::lock_guard lock(mutex);
        command_blocked = false;
        command_blocked_hint.store(false, std::memory_order_release);
        if (!producer_lanes.empty())
            for (const auto& lane : producer_lanes) if (lane) lane->unblock_commands();
    }

    [[nodiscard]] bool pop(SenderCommandSlot& command, std::span<char> scratch,
        MessageView& message) noexcept {
        if (pending_command_hint.load(std::memory_order_acquire) == 0) return false;
        std::lock_guard lock(mutex);
        if (count == 0 || command_blocked) return false;
        command = slots[head];
        if (command.payload_size > scratch.size()) {
            // Configuration guarantees the scratch covers every valid slot.
            auto& receipt = receipts[static_cast<std::size_t>(command.id % receipts.size())];
            if (receipt.occupied && receipt.value.id == command.id) {
                receipt.value.state = ReceiptState::failed;
                receipt.value.status = Status{ErrorCode::capacity_exceeded};
            }
        } else {
            std::memcpy(scratch.data(), arena.data() + command.payload_offset, command.payload_size);
            message = view_owned_message(scratch.first(command.payload_size));
        }
        return command.payload_size <= scratch.size();
    }

    void finish_command(SenderCommandSlot command) noexcept {
        std::lock_guard lock(mutex);
        if (count == 0 || slots[head].id != command.id) return;
        byte_read = command.reservation_begin + command.reservation_size;
        head = (head + 1) % slots.size();
        --count;
        pending_command_hint.store(count, std::memory_order_release);
        update_oldest_deadline_hint_locked();
        command_blocked = false;
    }

    [[nodiscard]] std::optional<SenderCommandSlot> expire_head(
        std::uint64_t now_ms) noexcept {
        if (max_pending_age_ms == 0) return {};
        const auto deadline = oldest_deadline_hint.load(std::memory_order_acquire);
        if (deadline == 0 || now_ms < deadline) return {};
        std::lock_guard lock(mutex);
        if (count == 0) {
            oldest_deadline_hint.store(0, std::memory_order_release);
            return {};
        }
        const auto command = slots[head];
        if (!pending_expired(command.accepted_ms, now_ms, max_pending_age_ms)) {
            oldest_deadline_hint.store(
                pending_deadline(command.accepted_ms, max_pending_age_ms),
                std::memory_order_release);
            return {};
        }
        auto& receipt = receipts[static_cast<std::size_t>(command.id % receipts.size())];
        if (receipt.occupied && receipt.value.id == command.id) {
            receipt.value.state = ReceiptState::expired;
            receipt.value.status = Status{ErrorCode::backlog_timeout};
            receipt.driver_receipt_id = 0;
        }
        byte_read = command.reservation_begin + command.reservation_size;
        head = (head + 1) % slots.size();
        --count;
        pending_command_hint.store(count, std::memory_order_release);
        update_oldest_deadline_hint_locked();
        return command;
    }

    [[nodiscard]] std::uint64_t next_expiry_deadline() const noexcept {
        return oldest_deadline_hint.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool can_enqueue() const noexcept {
        const auto current_life = life ? life->load(std::memory_order_acquire) : EngineLife::stopped;
        if (stopped.load(std::memory_order_acquire) || current_life != EngineLife::running ||
            !active.load(std::memory_order_acquire)) return false;
        std::lock_guard lock(mutex);
        if (count >= slots.size() || arena.empty() || slots.empty()) return false;
        return static_cast<std::size_t>(byte_write - byte_read) < arena.size();
    }

private:
    void update_oldest_deadline_hint_locked() noexcept {
        const auto deadline = count == 0 || max_pending_age_ms == 0
            ? 0 : pending_deadline(slots[head].accepted_ms, max_pending_age_ms);
        oldest_deadline_hint.store(deadline, std::memory_order_release);
    }
};

} // namespace nimblefix::detail
