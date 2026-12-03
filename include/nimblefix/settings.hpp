#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nimblefix/codec.hpp>
#include <nimblefix/protocol.hpp>
#include <nimblefix/schema.hpp>

namespace nimblefix {

struct LogonField {
    std::uint32_t tag{};
    std::string value;
    bool sensitive{};
};

struct LogonConfig {
    std::string username;
    std::string password;
    std::vector<LogonField> extra_fields;
    bool request_sequence_reset{};
};

enum class AuthenticationMethod : std::uint8_t { none, credentials, callback };

struct AuthenticationConfig {
    AuthenticationMethod method{AuthenticationMethod::none};
    std::string username;
    std::string password;
    bool require_tls{true};
    std::function<Status(const FlatMessageView &)> verify;
};

// A single trading window segment in the schedule's timezone (default UTC).
// Supports:
//   1. Daily or overnight windows (start_weekday < 0 && end_weekday < 0), using `weekdays` bitmask.
//   2. Multi-day continuous windows (start_weekday in 0..6, end_weekday in 0..6), e.g. Sunday 17:00 -> Friday 16:00.
//   3. Chained windows: multiple segments sharing the same non-zero `chain_group` share one logical
//      window_id (so reset_on_schedule_boundary does not reset between chained intra-day or weekly segments).
//      The logical cycle (24h for daily-only groups, 7d for groups containing a weekly window) is anchored
//      at the start of the first declared window in that `chain_group` (after merging any contiguous or
//      overlapping segments across midnight/week boundaries). Declare segments in logical trading-cycle
//      order (e.g. [{09:00-10:00}, {21:00-23:00}] for same-day, or [{22:00-23:30}, {00:30-02:00}] for
//      an overnight trading day with a midnight maintenance break).
struct ScheduleWindow {
    std::uint8_t weekdays{all_weekdays_mask};
    std::uint32_t start_second{0};
    std::uint32_t end_second{seconds_per_day};
    std::int8_t start_weekday{-1};
    std::int8_t end_weekday{-1};
    std::uint16_t chain_group{0};

    [[nodiscard]] static constexpr ScheduleWindow daily(
        std::uint8_t day_mask,
        std::uint32_t start_sec,
        std::uint32_t end_sec,
        std::uint16_t group = 0) noexcept {
        return ScheduleWindow{day_mask, start_sec, end_sec, -1, -1, group};
    }

    [[nodiscard]] static constexpr ScheduleWindow weekly(
        std::int8_t start_day,
        std::uint32_t start_sec,
        std::int8_t end_day,
        std::uint32_t end_sec,
        std::uint16_t group = 0) noexcept {
        return ScheduleWindow{all_weekdays_mask, start_sec, end_sec, start_day, end_day, group};
    }

    [[nodiscard]] constexpr bool is_weekly() const noexcept {
        return start_weekday >= 0 || end_weekday >= 0;
    }

    [[nodiscard]] constexpr Status validate() const noexcept {
        if (is_weekly()) {
            if (start_weekday < 0 || start_weekday > 6 || end_weekday < 0 || end_weekday > 6)
                return {ErrorCode::invalid_config};
            if (start_second >= seconds_per_day || end_second > seconds_per_day)
                return {ErrorCode::invalid_config};
            const std::uint32_t w_start =
                static_cast<std::uint32_t>(start_weekday) * seconds_per_day + start_second;
            const std::uint32_t w_end =
                (static_cast<std::uint32_t>(end_weekday) * seconds_per_day + end_second) %
                (7U * seconds_per_day);
            if (w_start == w_end) return {ErrorCode::invalid_config};
            return Status::success();
        }
        if (weekdays == 0 || (weekdays & ~all_weekdays_mask) != 0 ||
            start_second >= seconds_per_day || end_second > seconds_per_day ||
            start_second == end_second)
            return {ErrorCode::invalid_config};
        return Status::success();
    }
};

// Session schedule supporting UTC or IANA timezones (with automatic DST via TZif),
// single daily/overnight windows, multi-day weekly windows, and multi-segment chained windows.
// Bit 0 is Sunday .. Bit 6 is Saturday. An overnight window belongs to the weekday on which it starts.
struct SessionSchedule {
    bool enabled{};
    std::uint8_t weekdays{all_weekdays_mask};
    std::uint32_t start_second_utc{};
    std::uint32_t end_second_utc{seconds_per_day};
    // Opt-in EOD/BOD sequence reset on schedule window transition.
    // Requires enabled == true and SessionSettings::allow_sequence_reset == true.
    bool reset_on_schedule_boundary{false};
    // Optional IANA timezone name (e.g. "UTC", "America/New_York", "Europe/London", "Asia/Shanghai").
    // Empty means UTC (zero disk I/O, zero DST).
    std::string timezone{};
    // Optional multi-segment / chained schedule windows. When non-empty, supersedes the single
    // (weekdays, start_second_utc, end_second_utc) fields.
    std::vector<ScheduleWindow> windows{};

    [[nodiscard]] Status validate() const noexcept;

    // Returns the UTC epoch-second start of the schedule window (or chain group) containing `time`,
    // or 0 if `time` is outside the schedule (or the schedule is disabled/invalid).
    [[nodiscard]] std::int64_t window_id(std::chrono::system_clock::time_point time) const noexcept;

    [[nodiscard]] bool contains(std::chrono::system_clock::time_point time) const noexcept {
        if (!enabled)
            return true;
        return window_id(time) != 0;
    }
};

struct FlowControlConfig {
    std::size_t max_pending_messages{256};
    std::size_t max_pending_bytes{4U * 1024U * 1024U};
    std::size_t max_pending_inbound_messages{128};
    std::size_t max_pending_inbound_bytes{4U * 1024U * 1024U};
    std::uint32_t max_pending_age_ms{30'000};
    std::uint32_t max_delivery_age_ms{30'000};
    std::uint32_t receive_pause_timeout_ms{30'000};
    std::uint32_t write_stall_ms{30'000};
};

struct SessionSettings {
    FixVersion version{FixVersion::fix44};
    std::string qualifier;
    std::string default_appl_ver_id{appl_ver_id::fix50sp2};
    LogonConfig logon;
    AuthenticationConfig authentication;
    SessionSchedule schedule;
    std::optional<FlowControlConfig> flow_control;
    bool allow_sequence_reset{};
    bool emit_last_processed_seq{true};
    bool check_sending_time{true};
    std::uint32_t max_sending_time_skew_ms{120'000};
    TimestampPrecision timestamp_precision{TimestampPrecision::milliseconds};
    bool verify_checksum{true};
    UnexpectedFieldPolicy unexpected_field_policy{UnexpectedFieldPolicy::reject};
    // Optional per-session schema override for heterogeneous multi-schema engines.
    // The referenced SchemaDescriptor (and wire hints storage) must outlive the Engine/SessionDriver.
    const SchemaDescriptor* schema{nullptr};
    WireHints schema_wire_hints{};

    template <class Schema>
        requires requires {
            { Schema::descriptor() } -> std::same_as<const SchemaDescriptor&>;
            { Schema::wire_hints() } -> std::same_as<WireHints>;
        }
    SessionSettings& use_schema() noexcept {
        schema = &Schema::descriptor();
        schema_wire_hints = Schema::wire_hints();
        return *this;
    }

    SessionSettings& use_schema(const SchemaDescriptor& descriptor, WireHints hints = {}) noexcept {
        schema = &descriptor;
        schema_wire_hints = hints;
        return *this;
    }
};

[[nodiscard]] Status validate_session_settings(const SessionSettings &settings, bool acceptor,
                                               bool tls_enabled) noexcept;
[[nodiscard]] Status authenticate_logon(const AuthenticationConfig &authentication,
                                        const FlatMessageView &message, bool tls_enabled) noexcept;

} // namespace nimblefix
