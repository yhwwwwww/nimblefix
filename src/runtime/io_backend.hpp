#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include <nimblefix/connection_strategy.hpp>
#include <nimblefix/io_backend.hpp>
#include <nimblefix/status.hpp>

#include "../transport/tcp.hpp"

namespace nimblefix::detail {

inline constexpr std::uint32_t io_event_read  = 1U << 0U;
inline constexpr std::uint32_t io_event_write = 1U << 1U;
inline constexpr std::uint32_t io_event_error = 1U << 2U;
inline constexpr std::uint32_t io_event_hup   = 1U << 3U;

enum class IoCompletionKind : std::uint8_t {
    readiness, // Reactor readiness notification (epoll / busy_poll / io_uring POLL_ADD / tcpdirect zf_muxer).
    recv_done, // Proactor async RECV completion: result >= 0 bytes (0 == EOF), < 0 negated errno.
    send_done, // Proactor async SEND completion: result >= 0 bytes written, < 0 negated errno.
};

struct alignas(8) IoTag {
    std::uint8_t kind{};
    void* pointer{};
    int fd{-1};
    int fixed_slot{-1};
    int registered_fd{-1};
    std::uint32_t events{};
    std::uint32_t in_flight_polls{};
    bool poll_armed{};
};

struct IoCompletion {
    IoTag* tag{};
    IoCompletionKind kind{IoCompletionKind::readiness};
    std::uint32_t events{};
    std::int32_t result{};
};

// Pluggable I/O backend boundary separating FIX protocol/session logic from OS I/O multiplexing.
// Supports POSIX Reactor backends (epoll, busy_poll), Proactor backends (io_uring async RECV/SEND),
// and custom-transport kernel-bypass Reactor backends (Solarflare/AMD TCPDirect zf).
class IoBackend {
public:
    virtual ~IoBackend() = default;

    [[nodiscard]] virtual IoBackendKind kind() const noexcept = 0;
    [[nodiscard]] virtual bool supports_proactor() const noexcept = 0;
    // True when the backend owns user-space TCP listeners/streams (e.g. TCPDirect zockets)
    // instead of standard kernel POSIX socket file descriptors.
    [[nodiscard]] virtual bool uses_custom_transport() const noexcept { return false; }
    // True when wait() may sleep in the kernel when idle (controls WakeControl sleeping arming).
    [[nodiscard]] virtual bool may_block() const noexcept {
        return kind() != IoBackendKind::busy_poll;
    }

    virtual void sync_readiness(IoTag& tag, int fd, std::uint32_t desired_events) noexcept = 0;
    // Registers the engine's OS eventfd wake descriptor separately from custom-transport handles.
    virtual void sync_wake(IoTag& tag, int wake_fd) noexcept {
        sync_readiness(tag, wake_fd, io_event_read);
    }
    virtual void remove(IoTag& tag) noexcept = 0;

    [[nodiscard]] virtual bool submit_recv(IoTag& tag, int fd, std::span<char> buffer) noexcept {
        (void)tag; (void)fd; (void)buffer;
        return false;
    }
    [[nodiscard]] virtual bool submit_send(IoTag& tag, int fd, std::span<const char> buffer) noexcept {
        (void)tag; (void)fd; (void)buffer;
        return false;
    }
    virtual void cancel_fd(int fd) noexcept { (void)fd; }
    virtual void cancel_tag(IoTag& tag, int fd) noexcept {
        (void)tag;
        cancel_fd(fd);
    }
    virtual void flush_submissions() noexcept {}
    [[nodiscard]] virtual std::size_t registered_file_count() const noexcept { return 0; }

    // Custom-transport listener & stream operations (used only when uses_custom_transport() == true).
    // Returned integer handles are backend-owned opaque non-negative indices.
    [[nodiscard]] virtual Result<int> listen(std::string_view host, std::uint16_t port,
                                             int backlog, const SocketOptions& options) noexcept {
        (void)host; (void)port; (void)backlog; (void)options;
        return Status{ErrorCode::unsupported};
    }
    [[nodiscard]] virtual Result<BoundEndpoint> listener_local_endpoint(int listener_handle) const noexcept {
        (void)listener_handle;
        return Status{ErrorCode::unsupported};
    }
    [[nodiscard]] virtual Result<int> accept(int listener_handle) noexcept {
        (void)listener_handle;
        return Status{ErrorCode::unsupported};
    }
    [[nodiscard]] virtual Result<int> accept(int listener_handle, PeerAddress* peer_out) noexcept {
        if (peer_out != nullptr) *peer_out = PeerAddress{};
        return accept(listener_handle);
    }
    virtual void close_listener(int listener_handle) noexcept { (void)listener_handle; }

    [[nodiscard]] virtual Result<int> connect(std::string_view host, std::uint16_t port,
                                              bool& in_progress, const SocketOptions& options) noexcept {
        (void)host; (void)port; (void)in_progress; (void)options;
        return Status{ErrorCode::unsupported};
    }
    [[nodiscard]] virtual Status finish_connect(int stream_handle) noexcept {
        (void)stream_handle;
        return Status{ErrorCode::unsupported};
    }
    [[nodiscard]] virtual SocketIoResult read_stream(int stream_handle, std::span<char> output) noexcept {
        (void)stream_handle; (void)output;
        return {0, false, false, Status{ErrorCode::unsupported}};
    }
    [[nodiscard]] virtual SocketIoResult write_stream(int stream_handle, std::span<const char> input) noexcept {
        (void)stream_handle; (void)input;
        return {0, false, false, Status{ErrorCode::unsupported}};
    }
    [[nodiscard]] virtual SocketIoResult write_stream_batch(
        int stream_handle, std::span<const std::span<const char>> chunks) noexcept {
        if (chunks.empty()) return {};
        return write_stream(stream_handle, chunks[0]);
    }
    virtual void close_stream(int stream_handle) noexcept { (void)stream_handle; }

    // Submits queued SQEs (if any) and waits up to wait_ms for completions.
    // Returns completion count (>= 0), or -1 with errno set on error.
    [[nodiscard]] virtual int wait(std::span<IoCompletion> out, std::uint32_t wait_ms) noexcept = 0;
};

[[nodiscard]] Result<std::unique_ptr<IoBackend>> create_io_backend(
    const IoBackendConfig& config) noexcept;
[[nodiscard]] Result<std::unique_ptr<IoBackend>> create_tcpdirect_backend(
    const IoBackendConfig& config) noexcept;

using IoBackendTestFactory = Result<std::unique_ptr<IoBackend>> (*)(
    const IoBackendConfig& config) noexcept;
void set_io_backend_test_factory(IoBackendTestFactory factory) noexcept;

} // namespace nimblefix::detail
