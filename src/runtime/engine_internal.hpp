#pragma once

#include "sender_shared_state.hpp"
#include "io_backend.hpp"
#include "../transport/tcp.hpp"
#include "../transport/tls.hpp"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <system_error>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/eventfd.h>

namespace nimblefix::detail {

constexpr std::size_t no_index = std::numeric_limits<std::size_t>::max();
constexpr std::size_t io_byte_budget = 64U * 1024U;
constexpr std::size_t frame_budget = 16;
constexpr std::size_t read_chunk_size = 8192;

inline std::array<char, 32> wall_timestamp() noexcept {
    // Per-thread cached second prefix avoids strftime/snprintf/gmtime_r per frame.
    thread_local std::time_t cached_sec = -1;
    thread_local std::array<char, 32> cached_buf{};
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    if (ts.tv_sec != cached_sec) {
        cached_sec = ts.tv_sec;
        std::tm utc{};
        if (::gmtime_r(&ts.tv_sec, &utc) == nullptr) {
            std::memcpy(cached_buf.data(), "19700101-00:00:00.000000000", 28);
        } else {
            auto w2 = [](char* o, unsigned v) noexcept {
                o[0] = static_cast<char>('0' + (v / 10U) % 10U);
                o[1] = static_cast<char>('0' + v % 10U);
            };
            auto w4 = [](char* o, unsigned v) noexcept {
                o[0] = static_cast<char>('0' + (v / 1000U) % 10U);
                o[1] = static_cast<char>('0' + (v / 100U) % 10U);
                o[2] = static_cast<char>('0' + (v / 10U) % 10U);
                o[3] = static_cast<char>('0' + v % 10U);
            };
            w4(cached_buf.data() + 0, static_cast<unsigned>(utc.tm_year + 1900));
            w2(cached_buf.data() + 4, static_cast<unsigned>(utc.tm_mon + 1));
            w2(cached_buf.data() + 6, static_cast<unsigned>(utc.tm_mday));
            cached_buf[8] = '-';
            w2(cached_buf.data() + 9, static_cast<unsigned>(utc.tm_hour));
            cached_buf[11] = ':';
            w2(cached_buf.data() + 12, static_cast<unsigned>(utc.tm_min));
            cached_buf[14] = ':';
            w2(cached_buf.data() + 15, static_cast<unsigned>(utc.tm_sec));
            cached_buf[17] = '.';
            cached_buf[27] = '\0';
        }
    }
    const auto nsec = static_cast<unsigned>(ts.tv_nsec);
    const unsigned ms = nsec / 1'000'000U;
    const unsigned rem_us = nsec - ms * 1'000'000U;
    const unsigned us = rem_us / 1'000U;
    const unsigned ns = rem_us - us * 1'000U;
    auto w3 = [](char* o, unsigned v) noexcept {
        o[0] = static_cast<char>('0' + (v / 100U) % 10U);
        o[1] = static_cast<char>('0' + (v / 10U) % 10U);
        o[2] = static_cast<char>('0' + v % 10U);
    };
    w3(cached_buf.data() + 18, ms);
    w3(cached_buf.data() + 21, us);
    w3(cached_buf.data() + 24, ns);
    return cached_buf;
}

constexpr std::string_view timestamp_view(const std::array<char, 32>& value,
    TimestampPrecision precision = TimestampPrecision::milliseconds) noexcept {
    return {value.data(), timestamp_length(precision)};
}

inline bool plain_identifier(std::string_view value, std::size_t max_size) noexcept {
    if (value.empty() || value.size() > max_size) return false;
    for (const unsigned char c : value) {
        if (c < 0x21 || c > 0x7e || c == '=' || c == soh) return false;
    }
    return true;
}

inline bool same_identity_options(const SessionSettings& first, const SessionSettings& second) noexcept {
    return first.version == second.version && first.qualifier == second.qualifier;
}

inline std::string stable_session_key(std::string_view first, std::string_view second,
    const SessionSettings& settings) {
    return make_session_key(settings.version, first, second, settings.qualifier);
}

inline Status field_value(const FlatMessageView& message, std::uint32_t tag,
                   std::string_view& value) noexcept {
    auto found = message.find_unique(tag);
    if (!found.ok()) return found.status();
    value = found.value().value;
    return Status::success();
}

struct SessionControl;

struct RegisteredMessageHandler {
    std::string msg_type;
    EngineMessageCallback callback;
};

struct IgnoredMessageType {
    std::string msg_type;
    std::string reason;
};

struct DeliveryCompletion {
    std::shared_ptr<SessionControl> session;
    std::uint64_t generation{};
    DeliveryInfo info{};
    Status status{};
    std::size_t accepted_sends{};
    JournalLease journal_lease{};
    bool active_callback{};
};

inline thread_local const void* tls_inline_callback_impl = nullptr;

struct CallbackScope {
    std::size_t& depth;
    const void* prev_impl;
    CallbackScope(std::size_t& target, const void* impl_ptr) noexcept
        : depth(target), prev_impl(tls_inline_callback_impl) {
        ++depth;
        tls_inline_callback_impl = impl_ptr;
    }
    ~CallbackScope() noexcept {
        tls_inline_callback_impl = prev_impl;
        --depth;
    }
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;
};

struct SessionControl {
    std::string name;
    std::shared_ptr<SenderSharedState> sender;
    std::atomic<SessionState> state{SessionState::disconnected};
    std::atomic<bool> callback_in_flight{false};
    std::atomic<std::uint64_t> generation{0};
    std::atomic<ErrorCode> last_error{ErrorCode::none};
    std::atomic<int> last_error_tag{0};
    std::atomic<std::size_t> last_error_offset{0};
    std::atomic<std::uint64_t> next_inbound_seq{1}, next_outbound_seq{1};
    std::atomic<std::uint64_t> received_frames{0}, received_bytes{0}, written_bytes{0};
    std::atomic<std::uint64_t> outbound_frames{0};
    std::atomic<std::uint64_t> business_deliveries{0};
    std::atomic<std::size_t> pending_messages{0}, pending_bytes{0};
    std::atomic<std::size_t> pending_inbound_messages{0}, pending_inbound_bytes{0};
    std::atomic<bool> read_paused{false};
    std::atomic<std::size_t> active_endpoint_index{0};
    std::atomic<std::uint64_t> unexpected_fields{0};
    std::atomic<bool> deactivated{false};
    std::atomic<bool> removed{false};
    std::vector<LengthDataPair> wire_hint_pairs{};
    WireHints wire_hints{};
    bool verify_checksum{true};
    std::shared_ptr<TelemetryWriter> telemetry_owner;
    TelemetrySessionSlot* telemetry_slot{nullptr};
    bool prestart_admin_reset{};
    std::string prestart_admin_reset_reason;
    std::uint64_t callback_started_ms{};
    bool active_callback_pending{};
    std::uint64_t active_pending_generation{};
    RecordId callback_record_id{};
    std::uint64_t callback_generation{};
    std::size_t callback_commands_processed{};
    std::size_t callback_replies_appended{};
    std::size_t expiry_source_cursor{};
    Status callback_send_failure{};
    std::optional<DeliveryCompletion> pending_completion;

    ~SessionControl() {
        // Only recycle slots belonging to dynamically removed sessions. Live sessions
        // keep `occupied = 1` on normal engine shutdown so post-mortem TelemetryReader
        // inspection still sees final counters and stage histograms.
        if (telemetry_owner && telemetry_slot != nullptr &&
            removed.load(std::memory_order_acquire)) {
            telemetry_owner->release_session(telemetry_slot);
            telemetry_slot = nullptr;
        }
    }
};

inline Result<SendReceipt> queued_context_send(void* raw_state, MessageView message,
    std::uint64_t, std::string_view, DeliveryInfo info, std::size_t ordinal,
    std::uint64_t generation) noexcept {
    auto* state = static_cast<SenderSharedState*>(raw_state);
    return state == nullptr ? Result<SendReceipt>{Status{ErrorCode::engine_stopped}}
        : state->enqueue(message, info.record_id, ordinal, info.is_recovery,
            generation, state->schema_fingerprint);
}

struct EngineRuntime::Impl {
    enum class TargetKind : std::uint8_t { wake, listener, pending, peer };

    static IoTag make_tag(TargetKind k) noexcept {
        IoTag t{};
        t.kind = static_cast<std::uint8_t>(k);
        return t;
    }

    // RAII wrapper unifying kernel POSIX TcpStream and custom-transport IoBackend streams
    // (such as Solarflare/AMD TCPDirect zockets) with zero overhead on the POSIX path.
    class ManagedStream {
    public:
        ManagedStream() noexcept = default;
        explicit ManagedStream(TcpStream stream) noexcept : posix_(std::move(stream)) {}
        ManagedStream(IoBackend* backend, int handle) noexcept
            : backend_(backend), handle_(handle) {}
        ManagedStream(const ManagedStream&) = delete;
        ManagedStream& operator=(const ManagedStream&) = delete;
        ManagedStream(ManagedStream&& other) noexcept
            : posix_(std::move(other.posix_)),
              backend_(std::exchange(other.backend_, nullptr)),
              handle_(std::exchange(other.handle_, -1)) {}
        ManagedStream& operator=(ManagedStream&& other) noexcept {
            if (this == &other) return *this;
            close();
            posix_ = std::move(other.posix_);
            backend_ = std::exchange(other.backend_, nullptr);
            handle_ = std::exchange(other.handle_, -1);
            return *this;
        }
        ~ManagedStream() { close(); }

        [[nodiscard]] bool valid() const noexcept {
            return backend_ != nullptr ? (handle_ >= 0) : posix_.valid();
        }
        [[nodiscard]] int native_handle() const noexcept {
            return backend_ != nullptr ? handle_ : posix_.native_handle();
        }
        [[nodiscard]] SocketIoResult read(std::span<char> output) noexcept {
            return backend_ != nullptr ? backend_->read_stream(handle_, output)
                                       : posix_.read(output);
        }
        [[nodiscard]] SocketIoResult write(std::span<const char> input) noexcept {
            return backend_ != nullptr ? backend_->write_stream(handle_, input)
                                       : posix_.write(input);
        }
        [[nodiscard]] SocketIoResult write_batch(std::span<const std::span<const char>> chunks) noexcept {
            return backend_ != nullptr ? backend_->write_stream_batch(handle_, chunks)
                                       : posix_.write_batch(chunks);
        }
        [[nodiscard]] Status finish_connect() noexcept {
            return backend_ != nullptr ? backend_->finish_connect(handle_)
                                       : posix_.finish_connect();
        }
        void rearm_quickack() const noexcept {
            if (backend_ == nullptr) posix_.rearm_quickack();
        }
        void close() noexcept {
            if (backend_ != nullptr) {
                if (handle_ >= 0) {
                    backend_->close_stream(handle_);
                    handle_ = -1;
                }
                backend_ = nullptr;
            } else {
                posix_.close();
            }
        }

    private:
        TcpStream posix_{};
        IoBackend* backend_{nullptr};
        int handle_{-1};
    };

    class ManagedListener {
    public:
        ManagedListener() noexcept = default;
        explicit ManagedListener(TcpListener listener) noexcept : posix_(std::move(listener)) {}
        ManagedListener(IoBackend* backend, int handle) noexcept
            : backend_(backend), handle_(handle) {}
        ManagedListener(const ManagedListener&) = delete;
        ManagedListener& operator=(const ManagedListener&) = delete;
        ManagedListener(ManagedListener&& other) noexcept
            : posix_(std::move(other.posix_)),
              backend_(std::exchange(other.backend_, nullptr)),
              handle_(std::exchange(other.handle_, -1)) {}
        ManagedListener& operator=(ManagedListener&& other) noexcept {
            if (this == &other) return *this;
            close();
            posix_ = std::move(other.posix_);
            backend_ = std::exchange(other.backend_, nullptr);
            handle_ = std::exchange(other.handle_, -1);
            return *this;
        }
        ~ManagedListener() { close(); }

        [[nodiscard]] static Result<ManagedListener> bind(IoBackend* backend,
                                                          std::string_view host,
                                                          std::uint16_t port,
                                                          int backlog,
                                                          const SocketOptions& options) noexcept {
            if (backend != nullptr && backend->uses_custom_transport()) {
                auto created = backend->listen(host, port, backlog, options);
                if (!created.ok()) return created.status();
                return ManagedListener{backend, created.value()};
            }
            auto bound = TcpListener::bind(host, port, backlog, options);
            if (!bound.ok()) return bound.status();
            return ManagedListener{std::move(bound).value()};
        }

        [[nodiscard]] Result<ManagedStream> accept(PeerAddress* peer_out = nullptr) noexcept {
            if (backend_ != nullptr) {
                auto accepted = backend_->accept(handle_, peer_out);
                if (!accepted.ok()) return accepted.status();
                return ManagedStream{backend_, accepted.value()};
            }
            auto accepted = posix_.accept(peer_out);
            if (!accepted.ok()) return accepted.status();
            return ManagedStream{std::move(accepted).value()};
        }

        [[nodiscard]] Result<BoundEndpoint> local_endpoint() const noexcept {
            return backend_ != nullptr ? backend_->listener_local_endpoint(handle_)
                                       : posix_.local_endpoint();
        }
        [[nodiscard]] int native_handle() const noexcept {
            return backend_ != nullptr ? handle_ : posix_.native_handle();
        }
        [[nodiscard]] bool valid() const noexcept {
            return backend_ != nullptr ? (handle_ >= 0) : posix_.valid();
        }
        void close() noexcept {
            if (backend_ != nullptr) {
                if (handle_ >= 0) {
                    backend_->close_listener(handle_);
                    handle_ = -1;
                }
                backend_ = nullptr;
            } else {
                posix_.close();
            }
        }

    private:
        TcpListener posix_{};
        IoBackend* backend_{nullptr};
        int handle_{-1};
    };

    struct CidrRule {
        std::uint8_t family{0};
        std::array<std::uint8_t, 16> network{};
        std::uint8_t prefix_len{0};
    };

    struct TokenBucket {
        std::uint64_t tokens_milli{0};
        std::uint64_t last_ms{0};
        bool initialized{false};

        [[nodiscard]] bool try_consume(std::uint32_t rate_per_sec, std::uint32_t burst,
                                       std::uint64_t now_ms) noexcept {
            if (rate_per_sec == 0) return true;
            const std::uint64_t cap = static_cast<std::uint64_t>(burst == 0 ? rate_per_sec : burst) * 1000ULL;
            if (!initialized) {
                initialized = true;
                tokens_milli = cap;
                last_ms = now_ms;
            } else if (now_ms > last_ms) {
                const std::uint64_t elapsed = now_ms - last_ms;
                const std::uint64_t refill = (elapsed > cap / rate_per_sec + 1U)
                    ? cap : static_cast<std::uint64_t>(rate_per_sec) * elapsed;
                tokens_milli = std::min(cap, tokens_milli + refill);
                last_ms = now_ms;
            }
            if (tokens_milli < 1000ULL) return false;
            tokens_milli -= 1000ULL;
            return true;
        }
    };

    struct PerIpBucketEntry {
        std::uint8_t family{0};
        std::array<std::uint8_t, 16> addr{};
        TokenBucket bucket{};
    };

    struct AcceptFilterState {
        std::vector<CidrRule> allowlist{};
        TokenBucket global_bucket{};
        std::vector<PerIpBucketEntry> per_ip_buckets{};
        static constexpr std::size_t kMaxPerIpBuckets = 4096;
    };

    struct Listener {
        ListenerConfig config;
        std::optional<ManagedListener> socket;
        TcpEndpoint published;
        TlsContext tls_context;
        std::uint64_t accept_backoff_until{};
        IoTag io_tag{make_tag(TargetKind::listener)};
        bool handoff_only{false};
        AcceptFilterState filter{};
    };

    struct RemoteRoute {
        std::size_t listener_index{no_index};
        FixVersion version{FixVersion::fix44};
        std::string local_comp_id;
        std::string remote_comp_id;
        EngineRuntime* target{nullptr};
        bool verify_checksum{true};
        std::vector<LengthDataPair> wire_hint_pairs{};
    };

    struct HandoffItem {
        std::string listener_name;
        ManagedStream stream;
        std::optional<TlsStream> tls;
        std::string receive_buffer;
    };

    struct Peer;

    struct Acceptor {
        AcceptorConfig config;
        std::size_t listener_index{no_index};
        Peer* active{};
        std::shared_ptr<SessionControl> session;
        std::int64_t last_schedule_window_id{0};
        bool pending_offline_reset{false};
        std::string pending_offline_reset_reason;
    };

    enum class AdminCommandKind : std::uint8_t {
        logout,
        reconnect,
        sequence_reset,
        adjust_sequences,
        add_initiator,
        add_acceptor,
        remove_session,
        activate_session,
        deactivate_session,
        register_remote_route,
        unregister_remote_route,
    };

    struct AdminReply {
        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
        Status status{};
        std::optional<SessionHandle> handle{};
    };

    struct AdminCommand {
        AdminCommandKind kind{AdminCommandKind::logout};
        std::string session_name;
        std::string reason;
        std::uint64_t next_inbound{0};
        std::uint64_t next_outbound{0};
        std::optional<InitiatorConfig> initiator_config{};
        std::optional<AcceptorConfig> acceptor_config{};
        std::string route_listener_name;
        RemoteRoute remote_route{};
        std::shared_ptr<AdminReply> reply;
    };

    enum class Connection : std::uint8_t { disconnected, connecting, handshaking, connected };

    struct Peer {
        bool initiator{};
        bool closed{};
        bool disabled{};
        bool schedule_logout_sent{};
        SessionSettings settings;
        TlsConfig tls_config;
        TlsContext tls_context;
        std::optional<TlsStream> tls;
        std::uint64_t handshake_deadline{};
        std::uint64_t read_pause_since{};
        std::string name;
        std::string local_comp_id;
        std::string remote_comp_id;
        std::shared_ptr<SessionControl> session;
        std::uint64_t generation{};
        TcpEndpoint endpoint;
        detail::FailoverController failover;
        SocketOptions socket_options{};
        std::vector<LengthDataPair> wire_hint_pairs;
        WireHints wire_hints{};
        std::int64_t last_schedule_window_id{0};
        bool pending_admin_reset{false};
        std::string pending_admin_reset_reason;
        bool reached_active{};
        std::size_t acceptor_index{no_index};
        Connection connection{Connection::disconnected};
        ManagedStream stream;
        std::optional<SessionDriver> driver;
        std::string receive_buffer;
        std::size_t receive_head{};
        std::uint64_t reconnect_at{};
        std::uint64_t connect_deadline{};
        bool driver_connected{};
        bool shutdown_logout_sent{};
        RecordId deferred_delivery_id{};
        std::size_t dependent_reply_count{};
        std::size_t dependent_commands_processed{};
        Status dependent_send_failure{};
        std::optional<DeliveryCompletion> pending_completion;
        IoTag io_tag{make_tag(TargetKind::peer)};
        // Proactor (io_uring) owned async I/O buffers & in-flight guards.
        std::vector<char> uring_rx_buf;
        std::vector<char> uring_tx_buf;
        std::size_t uring_tx_size{};
        std::size_t uring_tx_offset{};
        std::uint64_t uring_tx_submit_ns{};
        bool uring_rx_in_flight{};
        bool uring_tx_in_flight{};
        bool uring_rx_eof_pending{};
        bool telemetry_probes{};
        const RegisteredMessageHandler* last_validated_handler{};

        [[nodiscard]] std::string_view unread_view() const noexcept {
            return {receive_buffer.data() + receive_head, receive_buffer.size() - receive_head};
        }
        [[nodiscard]] std::size_t unread_size() const noexcept {
            return receive_buffer.size() - receive_head;
        }
        void consume_receive(std::size_t n) noexcept {
            receive_head += n;
            if (receive_head >= receive_buffer.size()) {
                receive_buffer.clear();
                receive_head = 0;
            }
        }
        void compact_receive() noexcept {
            if (receive_head == 0) return;
            const std::size_t rem = receive_buffer.size() - receive_head;
            if (rem != 0) std::memmove(receive_buffer.data(), receive_buffer.data() + receive_head, rem);
            receive_buffer.resize(rem);
            receive_head = 0;
        }
        void clear_receive() noexcept {
            receive_buffer.clear();
            receive_head = 0;
        }
        [[nodiscard]] WireHints effective_wire_hints(WireHints fallback) const noexcept {
            return wire_hint_pairs.empty() ? fallback : wire_hints;
        }
    };

    struct Pending {
        bool closed{};
        std::size_t listener_index{no_index};
        ManagedStream stream;
        std::optional<TlsStream> tls;
        bool handshaking{};
        std::string receive_buffer;
        std::uint64_t deadline{};
        IoTag io_tag{make_tag(TargetKind::pending)};
    };

    struct DeliveryTask {
        std::shared_ptr<SessionControl> session;
        std::uint64_t generation{};
        DeliveryInfo info{};
        DeliveryLease lease{};
        std::size_t ring_offset{};
        std::size_t frame_size{};
        bool active_callback{};
    };

    struct DiagnosticRecord {
        std::array<char, 129> name{};
        std::size_t name_size{};
        Status status{};
    };

    // --- Core reactor, I/O, accept filter, and peer connection lifecycle (engine.cpp) ---
    explicit Impl(EngineConfig value, bool use_queued,
        const SchemaDescriptor* message_schema, WireHints schema_hints);
    ~Impl();
    [[nodiscard]] std::chrono::system_clock::time_point current_schedule_time() const noexcept;
    void fail_pending_admin_commands(Status reason) noexcept;
    void io_remove(IoTag& tag) noexcept;
    void io_sync(IoTag& tag, int fd, std::uint32_t desired) noexcept;
    void io_sync_wake(IoTag& tag, int fd) noexcept;
    void cancel_peer_proactor(Peer& peer) noexcept;
    void close_pending(Pending& item) noexcept;
    void close_all() noexcept;
    [[nodiscard]] Status validate_config() const noexcept;
    void wake() noexcept;
    [[nodiscard]] std::shared_ptr<SessionControl> make_session_control(
        std::string name, std::string local_comp, std::string remote_comp, const SessionSettings& settings);
    [[nodiscard]] Status dispatch_business(SessionContext& context,
        const FlatMessageView& message, const DeliveryInfo& info);
    void publish_snapshots() noexcept;
    SessionConfig make_session_config(const Peer& peer, SessionRole role) const;
    [[nodiscard]] Status open_driver(Peer& peer, SessionRole role) noexcept;
    [[nodiscard]] Status start_initiators() noexcept;
    [[nodiscard]] Status bind_listeners() noexcept;
    [[nodiscard]] Status create_storage_directory() noexcept;
    [[nodiscard]] Status begin_connect(Peer& peer, std::uint64_t now) noexcept;
    [[nodiscard]] Status connected_peer(Peer& peer, std::uint64_t now) noexcept;
    [[nodiscard]] static bool peer_waiting_graceful_callback(const Peer& peer) noexcept;
    void detach_closed_transport(Peer& peer) noexcept;
    void drop_peer(Peer& peer, Status reason, std::uint64_t now,
                   bool report) noexcept;
    [[nodiscard]] static bool parse_cidr_rule(std::string_view text, CidrRule& out) noexcept;
    [[nodiscard]] static Status compile_accept_filter(const AcceptFilterConfig& cfg,
                                                      AcceptFilterState& out) noexcept;
    [[nodiscard]] static bool is_ipv4_mapped_v6(const std::array<std::uint8_t, 16>& b) noexcept;
    [[nodiscard]] static bool matches_cidr(const PeerAddress& peer, const CidrRule& rule) noexcept;
    [[nodiscard]] static Status evaluate_accept_filter(Listener& listener,
                                                       const PeerAddress& peer,
                                                       std::uint64_t now) noexcept;
    [[nodiscard]] Status start_accepts(Listener& listener, std::size_t listener_index,
                                      std::uint64_t now) noexcept;
    [[nodiscard]] std::size_t match_acceptor(std::size_t listener_index,
        std::string_view sender, std::string_view target, FixVersion version) const noexcept;
    void pending_framing_policy(std::size_t listener_index,
        std::vector<LengthDataPair>& out_pairs, bool& out_verify_checksum) const;
    [[nodiscard]] Status adopt_pending(Pending& source, FrameView first_frame,
                                       std::uint64_t now) noexcept;
    [[nodiscard]] Status process_peer_buffer(Peer& peer, std::uint64_t now,
        bool* hit_budget = nullptr) noexcept;
    [[nodiscard]] bool has_complete_buffered_frame(Peer& peer) noexcept;
    [[nodiscard]] Status process_pending_buffer(Pending& connection,
                                               std::uint64_t now) noexcept;
    [[nodiscard]] Status read_peer(Peer& peer, std::uint64_t now) noexcept;
    [[nodiscard]] Status read_pending(Pending& connection,
                                      std::uint64_t now) noexcept;
    static WriteResult socket_writer(void* context, std::span<const char> bytes) noexcept;
    static WriteResult socket_batch_writer(void* context,
        std::span<const std::span<const char>> chunks) noexcept;
    [[nodiscard]] Status write_peer(Peer& peer, std::uint64_t now) noexcept;
    void proactor_arm_recv(Peer& peer) noexcept;
    [[nodiscard]] Status proactor_kick_send(Peer& peer, std::uint64_t now) noexcept;
    void handle_proactor_recv(Peer& peer, std::int32_t res, std::uint64_t now) noexcept;
    void handle_proactor_send(Peer& peer, std::int32_t res, std::uint64_t now) noexcept;
    void tick_sessions(std::uint64_t now) noexcept;
    void sweep_closed() noexcept;
    [[nodiscard]] std::uint64_t compute_deadline(std::uint64_t now) const noexcept;
    [[nodiscard]] Status begin_shutdown(std::uint64_t now) noexcept;
    bool shutdown_complete(std::uint64_t now) noexcept;
    [[nodiscard]] Status initialize_run() noexcept;
    [[nodiscard]] Status owner_iteration(std::uint32_t maximum_wait_ms);

    // --- Queued worker pool, sender draining, and async diagnostics (engine_workers.cpp) ---
    [[nodiscard]] Status enqueue_delivery(const DeliveryLease& lease,
        const std::shared_ptr<SessionControl>& session, std::uint64_t generation) noexcept;
    [[nodiscard]] Status enqueue_active_callback(
        const std::shared_ptr<SessionControl>& session, std::uint64_t generation) noexcept;
    [[nodiscard]] Status schedule_active_callback(
        const std::shared_ptr<SessionControl>& session, std::uint64_t generation) noexcept;
    void schedule_pending_active_callbacks() noexcept;
    [[nodiscard]] Status start_workers() noexcept;
    void stop_workers() noexcept;
    void discard_stopped_worker_state() noexcept;
    void worker_loop() noexcept;
    [[nodiscard]] bool pop_worker_completion(DeliveryCompletion& result) noexcept;
    [[nodiscard]] std::span<char> sender_scratch() noexcept;
    void note_sender_command_result(SessionControl& session,
        const SenderCommandSlot& command, const Result<SendReceipt>& result) noexcept;
    void expire_pending_commands(std::uint64_t now,
        std::size_t command_budget = 32) noexcept;
    void process_sender_commands(Peer& peer, std::uint64_t now_ms,
        std::size_t command_budget = 64) noexcept;
    void process_producer_lanes(Peer& peer, std::uint64_t now_ms,
        std::size_t command_budget = 64) noexcept;
    void collect_worker_completions() noexcept;
    [[nodiscard]] Peer* active_peer_for(const std::shared_ptr<SessionControl>& session) noexcept;
    [[nodiscard]] bool finish_worker_completions(std::uint64_t now) noexcept;
    [[nodiscard]] bool workers_idle() const noexcept;
    static constexpr std::string_view error_operation(Status status) noexcept {
        switch (status.code) {
        case ErrorCode::storage_full: case ErrorCode::corrupt_store: case ErrorCode::store_locked:
        case ErrorCode::identity_mismatch: case ErrorCode::unsupported_version: return "journal";
        case ErrorCode::tls_error: case ErrorCode::certificate_error: case ErrorCode::tls_handshake_timeout: return "tls";
        case ErrorCode::authentication_failed: return "authenticate";
        case ErrorCode::callback_failed: case ErrorCode::message_unhandled: return "deliver";
        case ErrorCode::connection_closed: case ErrorCode::write_stalled: case ErrorCode::io_error: return "transport";
        case ErrorCode::history_unavailable: return "replay";
        case ErrorCode::schema_mismatch: return "schema";
        case ErrorCode::invalid_config: return "configure";
        default: return "session";
        }
    }
    [[nodiscard]] Status start_diagnostics() noexcept;
    void stop_diagnostics() noexcept;
    void report_error(std::string_view name, Status status) noexcept;

    // --- Dynamic session lifecycle, admin commands, and cross-shard handoffs (engine_admin.cpp) ---
    void enqueue_handoff(HandoffItem item) noexcept;
    void drain_handoffs(std::uint64_t now) noexcept;
    [[nodiscard]] Status apply_offline_session_config(std::string_view session_name,
        SessionConfig& out_cfg, std::shared_ptr<SessionControl>& out_ctrl) const noexcept;
    [[nodiscard]] Status apply_offline_acceptor_reset(Acceptor& acc, std::string_view reason) noexcept;
    [[nodiscard]] Result<SessionHandle> add_initiator_impl(InitiatorConfig cfg,
                                                           bool running_now) noexcept;
    [[nodiscard]] Result<SessionHandle> add_acceptor_impl(AcceptorConfig cfg,
                                                          bool running_now) noexcept;
    [[nodiscard]] Status remove_session_impl(std::string_view session_name,
                                             std::uint64_t now, bool running_now) noexcept;
    [[nodiscard]] Status register_remote_route_impl(std::string_view listener_name,
                                                    RemoteRoute route) noexcept;
    [[nodiscard]] Status unregister_remote_route_impl(std::string_view listener_name,
                                                      FixVersion version,
                                                      std::string_view local_comp_id,
                                                      std::string_view remote_comp_id) noexcept;
    void register_session_telemetry(const std::shared_ptr<SessionControl>& control) noexcept;
    void retire_session_telemetry(const std::shared_ptr<SessionControl>& control) noexcept;
    [[nodiscard]] Status execute_admin_command(AdminCommand& cmd, std::uint64_t now,
                                               std::optional<SessionHandle>* out_handle = nullptr) noexcept;
    void drain_admin_commands(std::uint64_t now) noexcept;
    void drain_deferred_inline_admin(std::uint64_t now) noexcept;
    [[nodiscard]] Status submit_sync_admin(AdminCommand cmd,
                                           std::optional<SessionHandle>* out_handle = nullptr) noexcept;
    [[nodiscard]] Status submit_async_admin(AdminCommand cmd) noexcept;

    std::unique_ptr<IoBackend> io_backend;
    Status io_backend_status{};
    std::vector<IoCompletion> io_completions;
    IoTag wake_tag{make_tag(TargetKind::wake)};
    std::size_t rotation{};
    std::uint64_t last_tick_ms{};
    bool last_tick_valid{};
    bool iteration_finished{};
    Status final_status{};
    std::thread::id owner_thread;

    std::vector<DiagnosticRecord> diagnostic_records;
    std::thread diagnostic_thread;
    std::mutex diagnostic_mutex;
    std::condition_variable diagnostic_cv;
    std::size_t diagnostic_head{}, diagnostic_tail{}, diagnostic_count{};
    bool diagnostic_stopping{};
    std::atomic<bool> diagnostic_failure{false};
    std::atomic<std::uint64_t> diagnostics_dropped{0};

    EngineConfig config;
    std::shared_ptr<TelemetryWriter> telemetry;
    std::vector<InitiatorConfig> initiators;
    std::vector<std::shared_ptr<SessionControl>> initiator_sessions;
    std::vector<Listener> listeners;
    std::vector<RemoteRoute> remote_routes;
    std::mutex handoff_mutex;
    std::vector<HandoffItem> incoming_handoffs;
    std::atomic<bool> has_pending_handoffs{false};
    std::mutex admin_mutex;
    std::vector<AdminCommand> admin_commands;
    std::atomic<bool> has_admin_commands{false};
    std::size_t inline_callback_depth{0};
    std::vector<AdminCommand> deferred_inline_admin;
    std::vector<Acceptor> acceptors;
    mutable std::mutex sessions_mutex;
    std::vector<std::shared_ptr<SessionControl>> sessions;
    std::size_t pending_expiry_session_cursor{};
    std::vector<std::unique_ptr<Peer>> peers;
    std::vector<std::unique_ptr<Pending>> pending;
    std::vector<FieldView> field_scratch;
    std::vector<std::max_align_t> sender_scratch_words;
    EngineMessageCallback message_callback;
    std::vector<RegisteredMessageHandler> typed_handlers;
    std::vector<IgnoredMessageType> ignored_messages;
    EngineActiveCallback active_callback;
    EngineErrorCallback error_callback;
    bool queued{};
    const SchemaDescriptor* schema{};
    std::vector<LengthDataPair> wire_hint_pairs;
    WireHints wire_hints{};
    std::shared_ptr<std::atomic<EngineLife>> life;
    std::shared_ptr<WakeControl> wake_control;
    int wake_fd{-1};
    std::atomic<bool> stopping{false};
    std::atomic<bool> has_run{false};
    std::mutex endpoint_mutex;
    bool shutdown_started{};
    bool observer_failed{};
    std::uint64_t shutdown_deadline{};
    Status shutdown_status{};
    Status fatal_status{ErrorCode::callback_failed};
    std::vector<DeliveryTask> worker_tasks;
    std::vector<char> worker_ring_arena;
    std::vector<std::size_t> worker_ready;
    std::vector<std::size_t> worker_free_indices;
    std::vector<DeliveryCompletion> worker_completions;
    std::vector<std::thread> workers;
    mutable std::mutex worker_mutex;
    std::condition_variable worker_cv;
    std::size_t worker_ready_head{};
    std::size_t worker_ready_tail{};
    std::size_t worker_ready_count{};
    std::size_t worker_free_count{};
    std::size_t worker_completion_head{};
    std::size_t worker_completion_tail{};
    std::size_t worker_completion_count{};
    std::size_t worker_payload_bytes{};
    std::atomic<bool> worker_failure{false};
    bool workers_started{};
    bool worker_stopping{};
};

} // namespace nimblefix::detail
