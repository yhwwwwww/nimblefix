#include "io_backend.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#if defined(NIMBLEFIX_ENABLE_TCPDIRECT)
#include <zf/zf.h>
#endif

namespace nimblefix {

bool tcpdirect_available() noexcept {
#if defined(NIMBLEFIX_ENABLE_TCPDIRECT)
    static const bool runtime_ok = []() noexcept {
        const int rc = ::zf_init();
        if (rc < 0) return false;
        (void)::zf_deinit();
        return true;
    }();
    return runtime_ok;
#else
    return false;
#endif
}

} // namespace nimblefix

namespace nimblefix::detail {
namespace {

#if defined(NIMBLEFIX_ENABLE_TCPDIRECT)

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

[[nodiscard]] Status zf_error_to_status(int neg_rc) noexcept {
    const int err = neg_rc < 0 ? -neg_rc : neg_rc;
    if (err == ENOSYS || err == EOPNOTSUPP) return Status{ErrorCode::unsupported};
    return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)};
}

[[nodiscard]] Status zf_attr_error_to_status(int neg_rc) noexcept {
    const int err = neg_rc < 0 ? -neg_rc : neg_rc;
    if (err == EINVAL || err == ENOENT || err == ERANGE) return Status{ErrorCode::invalid_config};
    return zf_error_to_status(neg_rc);
}

[[nodiscard]] const char* ctpio_mode_string(TcpDirectCtpioMode mode) noexcept {
    switch (mode) {
    case TcpDirectCtpioMode::ct: return "ct";
    case TcpDirectCtpioMode::sf: return "sf";
    case TcpDirectCtpioMode::sf_np: return "sf-np";
    case TcpDirectCtpioMode::disabled: return "no";
    case TcpDirectCtpioMode::default_mode: return nullptr;
    }
    return nullptr;
}

[[nodiscard]] bool parse_ipv4_address(std::string_view host, bool allow_empty,
                                      in_addr& out_addr, bool& is_ipv6) noexcept {
    is_ipv6 = false;
    if (host.empty()) {
        if (!allow_empty) return false;
        out_addr.s_addr = htonl(INADDR_ANY);
        return true;
    }
    if (host.size() >= INET6_ADDRSTRLEN || host.find('\0') != std::string_view::npos) return false;
    std::array<char, INET6_ADDRSTRLEN> text{};
    std::memcpy(text.data(), host.data(), host.size());
    if (::inet_pton(AF_INET, text.data(), &out_addr) == 1) return true;
    in6_addr v6{};
    if (::inet_pton(AF_INET6, text.data(), &v6) == 1) {
        is_ipv6 = true;
    }
    return false;
}

// Process-wide ref-counted guard for zf_init() / zf_deinit().
class ZfLibraryGuard {
public:
    ZfLibraryGuard() noexcept = default;
    ZfLibraryGuard(const ZfLibraryGuard&) = delete;
    ZfLibraryGuard& operator=(const ZfLibraryGuard&) = delete;

    ZfLibraryGuard(ZfLibraryGuard&& other) noexcept
        : acquired_(std::exchange(other.acquired_, false)) {}

    ZfLibraryGuard& operator=(ZfLibraryGuard&& other) noexcept {
        if (this == &other) return *this;
        release();
        acquired_ = std::exchange(other.acquired_, false);
        return *this;
    }

    ~ZfLibraryGuard() { release(); }

    [[nodiscard]] Status acquire() noexcept {
        if (acquired_) return Status::success();
        std::lock_guard lock(mutex());
        if (refcount() == 0) {
            const int rc = ::zf_init();
            if (rc < 0) return zf_error_to_status(rc);
        }
        ++refcount();
        acquired_ = true;
        return Status::success();
    }

    void release() noexcept {
        if (!acquired_) return;
        acquired_ = false;
        std::lock_guard lock(mutex());
        if (refcount() > 0 && --refcount() == 0) {
            (void)::zf_deinit();
        }
    }

private:
    static std::mutex& mutex() noexcept {
        static std::mutex m;
        return m;
    }
    static std::size_t& refcount() noexcept {
        static std::size_t c = 0;
        return c;
    }

    bool acquired_{false};
};

// Solarflare / AMD TCPDirect (zf) kernel-bypass IoBackend.
//
// Owns a dedicated single-threaded zf_stack and zf_muxer_set, plus an auxiliary
// epoll fd combining zf_waitable_fd_get(stack) with the engine's OS eventfd wake_fd
// when IdleStrategy::sleep or IdleStrategy::hybrid_backoff enters kernel sleep.
//
// Because zf_muxer_wait() is strictly edge-triggered, each active zocket slot tracks
// latched readiness flags (rx_ready / tx_ready / accept_ready) cleared only when
// read_stream / write_stream / accept observes EAGAIN/ENOMEM, exposing exact
// level-triggered semantics to Engine without stalling under backpressure or
// partial read/write budgets.
class TcpDirectBackend final : public IoBackend {
public:
    static constexpr int kMaxRecvIov = 16;
    static constexpr std::size_t kInitialSlotCapacity = 128;

    TcpDirectBackend() noexcept = default;

    ~TcpDirectBackend() override {
        teardown();
    }

    [[nodiscard]] Status init(const IoBackendConfig& config) noexcept {
        const auto& td = config.tcpdirect_config;
        if (td.interface.empty() || td.interface.size() >= IFNAMSIZ ||
            td.interface.find('\0') != std::string::npos) {
            return Status{ErrorCode::invalid_config};
        }

        idle_strategy_ = config.idle_strategy;
        spin_iters_ = config.idle_spin_iterations;
        yield_iters_ = config.idle_yield_iterations;

        if (const auto st = lib_guard_.acquire(); !st.ok()) return st;

        int rc = ::zf_attr_alloc(&attr_);
        if (rc < 0 || attr_ == nullptr) {
            teardown();
            return zf_error_to_status(rc < 0 ? rc : -ENOMEM);
        }

        rc = ::zf_attr_set_str(attr_, "interface", td.interface.c_str());
        if (rc < 0) {
            teardown();
            return zf_attr_error_to_status(rc);
        }
        if (const char* ctpio = ctpio_mode_string(td.ctpio_mode); ctpio != nullptr) {
            rc = ::zf_attr_set_str(attr_, "ctpio_mode", ctpio);
            if (rc < 0) {
                teardown();
                return zf_attr_error_to_status(rc);
            }
        }
        if (td.rx_ring_max != 0) {
            rc = ::zf_attr_set_int(attr_, "rx_ring_max", static_cast<std::int64_t>(td.rx_ring_max));
            if (rc < 0) {
                teardown();
                return zf_attr_error_to_status(rc);
            }
        }
        if (td.tx_ring_max != 0) {
            rc = ::zf_attr_set_int(attr_, "tx_ring_max", static_cast<std::int64_t>(td.tx_ring_max));
            if (rc < 0) {
                teardown();
                return zf_attr_error_to_status(rc);
            }
        }
        if (td.max_tcp_endpoints != 0) {
            rc = ::zf_attr_set_int(attr_, "max_tcp_endpoints",
                                   static_cast<std::int64_t>(td.max_tcp_endpoints));
            if (rc < 0) {
                teardown();
                return zf_attr_error_to_status(rc);
            }
        }
        if (td.alt_count != 0) {
            rc = ::zf_attr_set_int(attr_, "alt_count", static_cast<std::int64_t>(td.alt_count));
            if (rc < 0) {
                teardown();
                return zf_attr_error_to_status(rc);
            }
        }
        rc = ::zf_attr_set_int(attr_, "reactor_spin_count",
                               static_cast<std::int64_t>(td.reactor_spin_count));
        if (rc < 0) {
            teardown();
            return zf_attr_error_to_status(rc);
        }
        rc = ::zf_attr_set_int(attr_, "tcp_delayed_ack", td.tcp_delayed_ack ? 1 : 0);
        if (rc < 0) {
            teardown();
            return zf_attr_error_to_status(rc);
        }
        if (td.rx_timestamping) {
            rc = ::zf_attr_set_int(attr_, "rx_timestamping", 1);
            if (rc < 0) {
                teardown();
                return zf_attr_error_to_status(rc);
            }
        }
        if (td.tx_timestamping) {
            rc = ::zf_attr_set_int(attr_, "tx_timestamping", 1);
            if (rc < 0) {
                teardown();
                return zf_attr_error_to_status(rc);
            }
        }

        rc = ::zf_stack_alloc(attr_, &stack_);
        if (rc < 0 || stack_ == nullptr) {
            teardown();
            return zf_error_to_status(rc < 0 ? rc : -ENODEV);
        }

        rc = ::zf_muxer_alloc(stack_, &muxer_);
        if (rc < 0 || muxer_ == nullptr) {
            teardown();
            return zf_error_to_status(rc < 0 ? rc : -ENOMEM);
        }

        // Auxiliary epoll for kernel sleep (IdleStrategy::sleep / hybrid_backoff)
        // multiplexing zf_waitable_fd_get(stack_) alongside the engine's OS eventfd wake_fd.
        sleep_epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (sleep_epoll_fd_ < 0) {
            const int err = errno;
            teardown();
            return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)};
        }

        int zfd = -1;
        rc = ::zf_waitable_fd_get(stack_, &zfd);
        if (rc == 0 && zfd >= 0) {
            zf_wait_fd_ = zfd; // Owned by zf_stack; never call ::close(zf_wait_fd_).
            epoll_event ev{};
            ev.events = EPOLLIN;
            ev.data.ptr = &zf_wake_sentinel_;
            if (::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_ADD, zf_wait_fd_, &ev) == 0) {
                zf_wait_fd_registered_ = true;
            }
        }

        try {
            const std::size_t cap = std::max<std::size_t>(
                kInitialSlotCapacity, static_cast<std::size_t>(td.max_tcp_endpoints) + 16U);
            slots_.reserve(cap);
            free_slots_.reserve(cap);
            active_handles_.reserve(cap);
            mux_events_.resize(128);
            sleep_events_.resize(8);
        } catch (...) {
            teardown();
            return Status{ErrorCode::capacity_exceeded};
        }

        return Status::success();
    }

    [[nodiscard]] IoBackendKind kind() const noexcept override { return IoBackendKind::tcpdirect; }
    [[nodiscard]] bool supports_proactor() const noexcept override { return false; }
    [[nodiscard]] bool uses_custom_transport() const noexcept override { return true; }
    [[nodiscard]] bool may_block() const noexcept override {
        return idle_strategy_ != IdleStrategy::busy_spin;
    }

    void sync_wake(IoTag& tag, int wake_fd) noexcept override {
        if (sleep_epoll_fd_ < 0) return;
        if (wake_fd < 0) {
            if (wake_fd_ >= 0) {
                (void)::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_DEL, wake_fd_, nullptr);
                wake_fd_ = -1;
            }
            wake_tag_ = nullptr;
            tag.fd = -1;
            tag.events = 0;
            tag.poll_armed = false;
            return;
        }
        if (wake_fd_ == wake_fd && wake_tag_ == &tag && tag.poll_armed) return;
        if (wake_fd_ >= 0 && wake_fd_ != wake_fd) {
            (void)::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_DEL, wake_fd_, nullptr);
            wake_fd_ = -1;
        }
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.ptr = &tag;
        if (::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_ADD, wake_fd, &ev) == 0 ||
            (errno == EEXIST && ::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_MOD, wake_fd, &ev) == 0)) {
            wake_fd_ = wake_fd;
            wake_tag_ = &tag;
            tag.fd = wake_fd;
            tag.events = io_event_read;
            tag.poll_armed = true;
        }
    }

    void remove(IoTag& tag) noexcept override {
        if (&tag == wake_tag_) {
            if (sleep_epoll_fd_ >= 0 && wake_fd_ >= 0) {
                (void)::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_DEL, wake_fd_, nullptr);
            }
            wake_fd_ = -1;
            wake_tag_ = nullptr;
            tag.fd = -1;
            tag.events = 0;
            tag.poll_armed = false;
            return;
        }
        if (auto* slot = find_slot(tag.fd); slot != nullptr && slot->armed_tag == &tag) {
            if (slot->in_muxer) {
                if (auto* w = slot_waitable(*slot); w != nullptr) {
                    (void)::zf_muxer_del(w);
                }
                slot->in_muxer = false;
            }
            slot->armed_tag = nullptr;
            slot->armed_events = 0;
            deactivate_handle(tag.fd);
        }
        tag.fd = -1;
        tag.events = 0;
        tag.poll_armed = false;
    }

    void sync_readiness(IoTag& tag, int handle, std::uint32_t desired_events) noexcept override {
        if (muxer_ == nullptr) return;
        if (handle < 0 || desired_events == 0) {
            remove(tag);
            return;
        }
        auto* slot = find_slot(handle);
        if (slot == nullptr) {
            remove(tag);
            return;
        }
        if (tag.fd == handle && tag.events == desired_events && tag.poll_armed &&
            slot->in_muxer && slot->armed_tag == &tag) {
            return;
        }
        if (tag.fd >= 0 && tag.fd != handle) {
            remove(tag);
        }
        auto* w = slot_waitable(*slot);
        if (w == nullptr) return;

        epoll_event ev{};
        ev.events = to_zf_epoll_events(desired_events);
        ev.data.u32 = static_cast<std::uint32_t>(handle);

        const int rc = slot->in_muxer
            ? ::zf_muxer_mod(w, &ev)
            : ::zf_muxer_add(muxer_, w, &ev);
        if (rc == 0) {
            slot->in_muxer = true;
            slot->armed_tag = &tag;
            slot->armed_events = desired_events;
            activate_handle(handle);
            tag.fd = handle;
            tag.events = desired_events;
            tag.poll_armed = true;
        }
    }

    [[nodiscard]] Result<int> listen(std::string_view host, std::uint16_t port,
                                     int backlog, const SocketOptions& options) noexcept override {
        (void)backlog;
        (void)options;
        if (stack_ == nullptr || attr_ == nullptr) return Status{ErrorCode::invalid_config};
        in_addr addr{};
        bool is_ipv6 = false;
        if (!parse_ipv4_address(host, true, addr, is_ipv6)) {
            return Status{is_ipv6 ? ErrorCode::unsupported : ErrorCode::invalid_value};
        }
        sockaddr_in laddr{};
        laddr.sin_family = AF_INET;
        laddr.sin_addr = addr;
        laddr.sin_port = htons(port);

        struct zftl* tl = nullptr;
        const int rc = ::zftl_listen(stack_, reinterpret_cast<const sockaddr*>(&laddr),
                                     sizeof(laddr), attr_, &tl);
        if (rc < 0 || tl == nullptr) {
            return zf_error_to_status(rc < 0 ? rc : -EIO);
        }
        auto allocated = allocate_slot();
        if (!allocated.ok()) {
            (void)::zftl_free(tl);
            return allocated.status();
        }
        const int handle = allocated.value();
        auto& slot = slots_[static_cast<std::size_t>(handle)];
        slot = Slot{};
        slot.kind = SlotKind::listener;
        slot.zftl = tl;
        return handle;
    }

    [[nodiscard]] Result<BoundEndpoint> listener_local_endpoint(int listener_handle) const noexcept override {
        const auto* slot = find_slot(listener_handle);
        if (slot == nullptr || slot->kind != SlotKind::listener || slot->zftl == nullptr) {
            return Status{ErrorCode::invalid_value};
        }
        sockaddr_in addr{};
        socklen_t len = sizeof(addr);
        ::zftl_getname(slot->zftl, reinterpret_cast<sockaddr*>(&addr), &len);
        char ip_buf[INET_ADDRSTRLEN]{};
        if (::inet_ntop(AF_INET, &addr.sin_addr, ip_buf, sizeof(ip_buf)) == nullptr) {
            return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(errno)};
        }
        try {
            return BoundEndpoint{std::string{ip_buf}, ntohs(addr.sin_port)};
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    [[nodiscard]] Result<int> accept(int listener_handle) noexcept override {
        auto* slot = find_slot(listener_handle);
        if (slot == nullptr || slot->kind != SlotKind::listener || slot->zftl == nullptr) {
            return Status{ErrorCode::invalid_value};
        }
        struct zft* ts = nullptr;
        const int rc = ::zftl_accept(slot->zftl, &ts);
        if (rc == -EAGAIN || rc == -EWOULDBLOCK) {
            slot->accept_ready = false;
            return Status{ErrorCode::need_more};
        }
        if (rc < 0 || ts == nullptr) {
            slot->accept_ready = false;
            return zf_error_to_status(rc < 0 ? rc : -EIO);
        }
        auto allocated = allocate_slot();
        if (!allocated.ok()) {
            (void)::zft_free(ts);
            return allocated.status();
        }
        const int handle = allocated.value();
        auto& child = slots_[static_cast<std::size_t>(handle)];
        child = Slot{};
        child.kind = SlotKind::stream;
        child.zft = ts;
        child.tx_ready = true;
        return handle;
    }

    void close_listener(int listener_handle) noexcept override {
        auto* slot = find_slot(listener_handle);
        if (slot == nullptr || slot->kind != SlotKind::listener) return;
        detach_slot_from_muxer(*slot, listener_handle);
        if (slot->zftl != nullptr) {
            (void)::zftl_free(slot->zftl);
            slot->zftl = nullptr;
        }
        release_slot(listener_handle);
    }

    [[nodiscard]] Result<int> connect(std::string_view host, std::uint16_t port,
                                      bool& in_progress, const SocketOptions& options) noexcept override {
        in_progress = false;
        if (stack_ == nullptr || attr_ == nullptr) return Status{ErrorCode::invalid_config};
        if (port == 0) return Status{ErrorCode::invalid_value};

        in_addr remote_addr{};
        bool is_ipv6 = false;
        if (!parse_ipv4_address(host, false, remote_addr, is_ipv6)) {
            return Status{is_ipv6 ? ErrorCode::unsupported : ErrorCode::invalid_value};
        }

        in_addr local_addr{};
        const bool bind_local = !options.local_bind_ip.empty() || options.local_bind_port != 0;
        if (bind_local) {
            bool local_v6 = false;
            if (!parse_ipv4_address(options.local_bind_ip, true, local_addr, local_v6)) {
                return Status{local_v6 ? ErrorCode::unsupported : ErrorCode::invalid_value};
            }
        }

        struct zft_handle* zhandle = nullptr;
        int rc = ::zft_alloc(stack_, attr_, &zhandle);
        if (rc < 0 || zhandle == nullptr) {
            return zf_error_to_status(rc < 0 ? rc : -ENOMEM);
        }

        if (bind_local) {
            sockaddr_in laddr{};
            laddr.sin_family = AF_INET;
            laddr.sin_addr = local_addr;
            laddr.sin_port = htons(options.local_bind_port);
            rc = ::zft_addr_bind(zhandle, reinterpret_cast<const sockaddr*>(&laddr), sizeof(laddr), 0);
            if (rc < 0) {
                (void)::zft_handle_free(zhandle);
                return zf_error_to_status(rc);
            }
        }

        sockaddr_in raddr{};
        raddr.sin_family = AF_INET;
        raddr.sin_addr = remote_addr;
        raddr.sin_port = htons(port);

        struct zft* ts = nullptr;
        rc = ::zft_connect(zhandle, reinterpret_cast<const sockaddr*>(&raddr), sizeof(raddr), &ts);
        if (rc < 0 || ts == nullptr) {
            // Per TCPDirect contract, zft_connect() only consumes zhandle on success.
            (void)::zft_handle_free(zhandle);
            return zf_error_to_status(rc < 0 ? rc : -EIO);
        }

        auto allocated = allocate_slot();
        if (!allocated.ok()) {
            (void)::zft_free(ts);
            return allocated.status();
        }

        const int state = ::zft_state(ts);
        in_progress = (state != TCP_ESTABLISHED);

        const int handle = allocated.value();
        auto& slot = slots_[static_cast<std::size_t>(handle)];
        slot = Slot{};
        slot.kind = SlotKind::stream;
        slot.zft = ts;
        slot.connecting = in_progress;
        slot.tx_ready = !in_progress;
        return handle;
    }

    [[nodiscard]] Status finish_connect(int stream_handle) noexcept override {
        auto* slot = find_slot(stream_handle);
        if (slot == nullptr || slot->kind != SlotKind::stream || slot->zft == nullptr) {
            return Status{ErrorCode::invalid_value};
        }
        if (stack_ != nullptr) {
            (void)::zf_reactor_perform(stack_);
        }
        const int err = ::zft_error(slot->zft);
        if (err != 0) {
            return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)};
        }
        const int state = ::zft_state(slot->zft);
        if (state == TCP_ESTABLISHED) {
            slot->connecting = false;
            slot->tx_ready = true;
            return Status::success();
        }
        if (state == TCP_SYN_SENT || state == TCP_SYN_RECV) {
            slot->tx_ready = false;
            return Status{ErrorCode::need_more};
        }
        return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(ECONNREFUSED)};
    }

    [[nodiscard]] SocketIoResult read_stream(int stream_handle, std::span<char> output) noexcept override {
        auto* slot = find_slot(stream_handle);
        if (slot == nullptr || slot->kind != SlotKind::stream || slot->zft == nullptr) {
            return {0, false, true, Status{ErrorCode::invalid_value}};
        }
        if (output.empty()) return {};
        if (slot->eof_seen) {
            slot->rx_ready = false;
            return {0, false, true, Status::success()};
        }

        alignas(struct zft_msg) alignas(iovec)
            unsigned char raw[sizeof(struct zft_msg) + static_cast<std::size_t>(kMaxRecvIov) * sizeof(iovec)]{};
        auto* msg = ::new (raw) zft_msg{};
        msg->iovcnt = kMaxRecvIov;
        ::zft_zc_recv(slot->zft, msg, 0);

        if (msg->iovcnt <= 0) {
            slot->rx_ready = false;
            const int err = ::zft_error(slot->zft);
            if (err != 0) {
                return {0, false, false, Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)}};
            }
            const int state = ::zft_state(slot->zft);
            if (state == TCP_CLOSE || state == TCP_CLOSE_WAIT ||
                state == TCP_CLOSING || state == TCP_LAST_ACK || state == TCP_TIME_WAIT) {
                slot->eof_seen = true;
                return {0, false, true, Status::success()};
            }
            return {0, true, false, Status::success()};
        }

        std::size_t total_available = 0;
        std::size_t copied = 0;
        bool saw_zero_len_eof = false;
        const int iov_count = std::min(msg->iovcnt, kMaxRecvIov);
        for (int i = 0; i < iov_count; ++i) {
            const std::size_t seg_len = msg->iov[i].iov_len;
            if (seg_len == 0) {
                saw_zero_len_eof = true;
                continue;
            }
            total_available += seg_len;
            if (copied < output.size()) {
                const std::size_t take = std::min(seg_len, output.size() - copied);
                std::memcpy(output.data() + copied, msg->iov[i].iov_base, take);
                copied += take;
            }
        }

        if (copied < total_available) {
            const int rc = ::zft_zc_recv_done_some(slot->zft, msg, copied);
            if (rc < 0) {
                slot->rx_ready = false;
                return {0, false, false, zf_error_to_status(rc)};
            }
            // Remaining payload is still queued in TCPDirect's RX ring.
            slot->rx_ready = true;
            return {copied, false, false, Status::success()};
        }

        const int rc = ::zft_zc_recv_done(slot->zft, msg);
        if (copied > 0) {
            if (rc == 0 || saw_zero_len_eof) {
                slot->eof_seen = true;
                slot->rx_ready = true; // Deliver EOF on the subsequent read_stream() call.
            } else {
                slot->rx_ready = (msg->pkts_left > 0);
            }
            return {copied, false, false, Status::success()};
        }

        if (rc == 0 || saw_zero_len_eof) {
            slot->eof_seen = true;
            slot->rx_ready = false;
            return {0, false, true, Status::success()};
        }
        if (rc < 0) {
            slot->rx_ready = false;
            return {0, false, false, zf_error_to_status(rc)};
        }
        slot->rx_ready = (msg->pkts_left > 0);
        return {0, true, false, Status::success()};
    }

    [[nodiscard]] SocketIoResult write_stream(int stream_handle, std::span<const char> input) noexcept override {
        auto* slot = find_slot(stream_handle);
        if (slot == nullptr || slot->kind != SlotKind::stream || slot->zft == nullptr) {
            return {0, false, true, Status{ErrorCode::invalid_value}};
        }
        if (input.empty()) return {};

        auto attempt_send = [&]() noexcept -> ssize_t {
            ssize_t rc = ::zft_send_single(slot->zft, input.data(), input.size(), 0);
            if (rc == -EMSGSIZE) {
                iovec iov{};
                iov.iov_base = const_cast<char*>(input.data());
                iov.iov_len = input.size();
                rc = ::zft_send(slot->zft, &iov, 1, 0);
            }
            return rc;
        };

        ssize_t rc = attempt_send();
        if ((rc == -EAGAIN || rc == -EWOULDBLOCK || rc == -ENOMEM) && stack_ != nullptr) {
            // Reclaim completed TX descriptors once before reporting backpressure.
            if (::zf_reactor_perform(stack_) > 0) {
                rc = attempt_send();
            }
        }
        if (rc > 0) {
            slot->tx_ready = true;
            return {static_cast<std::size_t>(rc), false, false, Status::success()};
        }
        if (rc == 0) {
            slot->tx_ready = false;
            return {0, false, true, Status::success()};
        }
        if (rc == -EAGAIN || rc == -EWOULDBLOCK || rc == -ENOMEM) {
            slot->tx_ready = false;
            return {0, true, false, Status::success()};
        }
        slot->tx_ready = false;
        return {0, false, false, zf_error_to_status(static_cast<int>(rc))};
    }

    [[nodiscard]] SocketIoResult write_stream_batch(
        int stream_handle, std::span<const std::span<const char>> chunks) noexcept override {
        auto* slot = find_slot(stream_handle);
        if (slot == nullptr || slot->kind != SlotKind::stream || slot->zft == nullptr) {
            return {0, false, true, Status{ErrorCode::invalid_value}};
        }
        if (chunks.empty()) return {};

        std::array<iovec, 64> iov{};
        int count_iov = 0;
        for (const auto& chunk : chunks) {
            if (chunk.empty()) continue;
            if (count_iov >= static_cast<int>(iov.size())) break;
            iov[static_cast<std::size_t>(count_iov)].iov_base = const_cast<char*>(chunk.data());
            iov[static_cast<std::size_t>(count_iov)].iov_len = chunk.size();
            ++count_iov;
        }
        if (count_iov == 0) return {};
        if (count_iov == 1) {
            return write_stream(stream_handle,
                                std::span<const char>{static_cast<const char*>(iov[0].iov_base), iov[0].iov_len});
        }

        ssize_t rc = ::zft_send(slot->zft, iov.data(), count_iov, 0);
        if ((rc == -EAGAIN || rc == -EWOULDBLOCK || rc == -ENOMEM) && stack_ != nullptr) {
            if (::zf_reactor_perform(stack_) > 0) {
                rc = ::zft_send(slot->zft, iov.data(), count_iov, 0);
            }
        }
        if (rc > 0) {
            slot->tx_ready = true;
            return {static_cast<std::size_t>(rc), false, false, Status::success()};
        }
        if (rc == 0) {
            slot->tx_ready = false;
            return {0, false, true, Status::success()};
        }
        if (rc == -EAGAIN || rc == -EWOULDBLOCK || rc == -ENOMEM) {
            slot->tx_ready = false;
            return {0, true, false, Status::success()};
        }
        slot->tx_ready = false;
        return {0, false, false, zf_error_to_status(static_cast<int>(rc))};
    }

    void close_stream(int stream_handle) noexcept override {
        auto* slot = find_slot(stream_handle);
        if (slot == nullptr || slot->kind != SlotKind::stream) return;
        detach_slot_from_muxer(*slot, stream_handle);
        if (slot->zft != nullptr) {
            (void)::zft_shutdown_tx(slot->zft);
            (void)::zft_free(slot->zft);
            slot->zft = nullptr;
        }
        release_slot(stream_handle);
    }

    [[nodiscard]] int wait(std::span<IoCompletion> out, std::uint32_t wait_ms) noexcept override {
        if (muxer_ == nullptr || stack_ == nullptr || out.empty()) return 0;
        if (mux_events_.size() < out.size()) {
            try {
                mux_events_.resize(out.size());
            } catch (...) {
                errno = ENOMEM;
                return -1;
            }
        }

        // 1. Zero-syscall TCPDirect reactor poll + edge latching.
        if (const int rc = poll_muxer_edges(); rc < 0) {
            errno = -rc;
            return -1;
        }

        std::size_t count = collect_ready_completions(out);
        if (count > 0) {
            idle_count_ = 0;
            return static_cast<int>(count);
        }

        if (wait_ms == 0) return 0;

        bool spinning = false;
        bool yielding = false;
        if (idle_strategy_ == IdleStrategy::busy_spin) {
            spinning = true;
        } else if (idle_strategy_ == IdleStrategy::hybrid_backoff) {
            if (idle_count_ < spin_iters_) {
                spinning = true;
            } else if (idle_count_ < spin_iters_ + yield_iters_) {
                yielding = true;
            }
        }

        if (spinning) {
            cpu_relax();
            if (idle_strategy_ == IdleStrategy::hybrid_backoff) ++idle_count_;
            return 0;
        }
        if (yielding) {
            ::sched_yield();
            ++idle_count_;
            return 0;
        }

        // 2. Sleep phase: prime NIC waitable fd, re-check for race-free packet arrival,
        //    then sleep in epoll_wait across (zf_wait_fd_, wake_fd_).
        if (zf_wait_fd_registered_) {
            (void)::zf_waitable_fd_prime(stack_);
            if (const int rc = poll_muxer_edges(); rc < 0) {
                errno = -rc;
                return -1;
            }
            count = collect_ready_completions(out);
            if (count > 0) {
                idle_count_ = 0;
                return static_cast<int>(count);
            }
        }

        if (sleep_epoll_fd_ < 0) return 0;
        const int ep_ready = ::epoll_wait(
            sleep_epoll_fd_, sleep_events_.data(),
            static_cast<int>(sleep_events_.size()),
            static_cast<int>(wait_ms));
        if (ep_ready < 0) {
            return -1; // errno preserved (e.g. EINTR)
        }

        for (int i = 0; i < ep_ready && count < out.size(); ++i) {
            void* ptr = sleep_events_[static_cast<std::size_t>(i)].data.ptr;
            if (ptr == wake_tag_ && wake_tag_ != nullptr) {
                out[count++] = IoCompletion{
                    wake_tag_, IoCompletionKind::readiness, io_event_read, 0};
            }
        }

        if (const int rc = poll_muxer_edges(); rc < 0) {
            if (count > 0) {
                idle_count_ = 0;
                return static_cast<int>(count);
            }
            errno = -rc;
            return -1;
        }
        if (count < out.size()) {
            count += collect_ready_completions(out.subspan(count));
        }
        if (count > 0) idle_count_ = 0;
        return static_cast<int>(count);
    }

private:
    enum class SlotKind : std::uint8_t { empty, stream, listener };

    struct Slot {
        SlotKind kind{SlotKind::empty};
        struct zft* zft{nullptr};
        struct zftl* zftl{nullptr};
        IoTag* armed_tag{nullptr};
        std::uint32_t armed_events{0};
        std::uint32_t err_events{0};
        std::size_t active_pos{static_cast<std::size_t>(-1)};
        bool in_muxer{false};
        bool connecting{false};
        bool rx_ready{false};
        bool tx_ready{false};
        bool accept_ready{false};
        bool eof_seen{false};
    };

    [[nodiscard]] static std::uint32_t to_zf_epoll_events(std::uint32_t mask) noexcept {
        std::uint32_t ev = 0;
        if (mask & io_event_read) ev |= EPOLLIN | EPOLLRDHUP;
        if (mask & io_event_write) ev |= EPOLLOUT;
        return ev;
    }

    [[nodiscard]] static struct zf_waitable* slot_waitable(const Slot& slot) noexcept {
        if (slot.kind == SlotKind::stream && slot.zft != nullptr) {
            return ::zft_to_waitable(slot.zft);
        }
        if (slot.kind == SlotKind::listener && slot.zftl != nullptr) {
            return ::zftl_to_waitable(slot.zftl);
        }
        return nullptr;
    }

    [[nodiscard]] Slot* find_slot(int handle) noexcept {
        if (handle < 0 || static_cast<std::size_t>(handle) >= slots_.size()) return nullptr;
        auto& slot = slots_[static_cast<std::size_t>(handle)];
        return slot.kind == SlotKind::empty ? nullptr : &slot;
    }

    [[nodiscard]] const Slot* find_slot(int handle) const noexcept {
        if (handle < 0 || static_cast<std::size_t>(handle) >= slots_.size()) return nullptr;
        const auto& slot = slots_[static_cast<std::size_t>(handle)];
        return slot.kind == SlotKind::empty ? nullptr : &slot;
    }

    [[nodiscard]] Result<int> allocate_slot() noexcept {
        if (!free_slots_.empty()) {
            const int handle = free_slots_.back();
            free_slots_.pop_back();
            return handle;
        }
        try {
            const int handle = static_cast<int>(slots_.size());
            slots_.emplace_back();
            return handle;
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

    void release_slot(int handle) noexcept {
        if (handle < 0 || static_cast<std::size_t>(handle) >= slots_.size()) return;
        deactivate_handle(handle);
        slots_[static_cast<std::size_t>(handle)] = Slot{};
        try {
            free_slots_.push_back(handle);
        } catch (...) {
            // Free list already pre-reserved; ignoring prevents termination in noexcept close.
        }
    }

    void activate_handle(int handle) noexcept {
        auto* slot = find_slot(handle);
        if (slot == nullptr || slot->active_pos != static_cast<std::size_t>(-1)) return;
        try {
            slot->active_pos = active_handles_.size();
            active_handles_.push_back(handle);
        } catch (...) {
            slot->active_pos = static_cast<std::size_t>(-1);
        }
    }

    void deactivate_handle(int handle) noexcept {
        if (handle < 0 || static_cast<std::size_t>(handle) >= slots_.size()) return;
        auto& slot = slots_[static_cast<std::size_t>(handle)];
        const std::size_t pos = slot.active_pos;
        if (pos == static_cast<std::size_t>(-1) || pos >= active_handles_.size()) return;
        const int last_handle = active_handles_.back();
        active_handles_[pos] = last_handle;
        active_handles_.pop_back();
        if (last_handle != handle && last_handle >= 0 &&
            static_cast<std::size_t>(last_handle) < slots_.size()) {
            slots_[static_cast<std::size_t>(last_handle)].active_pos = pos;
        }
        slot.active_pos = static_cast<std::size_t>(-1);
    }

    void detach_slot_from_muxer(Slot& slot, int handle) noexcept {
        if (slot.in_muxer) {
            if (auto* w = slot_waitable(slot); w != nullptr) {
                (void)::zf_muxer_del(w);
            }
            slot.in_muxer = false;
        }
        if (slot.armed_tag != nullptr && slot.armed_tag->fd == handle) {
            slot.armed_tag->fd = -1;
            slot.armed_tag->events = 0;
            slot.armed_tag->poll_armed = false;
        }
        slot.armed_tag = nullptr;
        slot.armed_events = 0;
        deactivate_handle(handle);
    }

    [[nodiscard]] int poll_muxer_edges() noexcept {
        int total = 0;
        const int cap = static_cast<int>(mux_events_.size());
        for (;;) {
            const int n = ::zf_muxer_wait(muxer_, mux_events_.data(), cap, 0);
            if (n < 0) {
                if (n == -EINTR) return total;
                return total > 0 ? total : n;
            }
            for (int i = 0; i < n; ++i) {
                const auto& ev = mux_events_[static_cast<std::size_t>(i)];
                const int handle = static_cast<int>(ev.data.u32);
                auto* slot = find_slot(handle);
                if (slot == nullptr) continue;
                if (slot->kind == SlotKind::listener) {
                    if (ev.events & EPOLLIN) slot->accept_ready = true;
                } else if (slot->kind == SlotKind::stream) {
                    if (ev.events & (EPOLLIN | EPOLLRDHUP)) slot->rx_ready = true;
                    if (ev.events & EPOLLOUT) slot->tx_ready = true;
                }
                if (ev.events & EPOLLERR) slot->err_events |= io_event_error;
                if (ev.events & (EPOLLHUP | EPOLLRDHUP)) slot->err_events |= io_event_hup;
            }
            total += n;
            if (n < cap) break;
        }
        return total;
    }

    [[nodiscard]] std::size_t collect_ready_completions(std::span<IoCompletion> out) noexcept {
        std::size_t count = 0;
        const std::size_t n = active_handles_.size();
        if (n == 0 || out.empty()) return 0;
        const std::size_t start = scan_cursor_ % n;
        for (std::size_t offset = 0; offset < n && count < out.size(); ++offset) {
            const int handle = active_handles_[(start + offset) % n];
            auto* slot = find_slot(handle);
            if (slot == nullptr || slot->armed_tag == nullptr) continue;

            std::uint32_t ev = slot->err_events;
            if (slot->kind == SlotKind::listener) {
                if ((slot->armed_events & io_event_read) && slot->accept_ready) {
                    ev |= io_event_read;
                }
            } else if (slot->kind == SlotKind::stream) {
                if ((slot->armed_events & io_event_read) && slot->rx_ready) {
                    ev |= io_event_read;
                }
                if ((slot->armed_events & io_event_write) && slot->tx_ready) {
                    ev |= io_event_write;
                }
            }
            if (ev != 0) {
                slot->err_events = 0;
                out[count++] = IoCompletion{slot->armed_tag, IoCompletionKind::readiness, ev, 0};
            }
        }
        scan_cursor_ = (start + 1U) % n;
        return count;
    }

    void teardown() noexcept {
        // 1. Detach and close all open TCPDirect zockets/listeners before freeing muxer & stack.
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            if (slot.kind == SlotKind::empty) continue;
            detach_slot_from_muxer(slot, static_cast<int>(i));
            if (slot.kind == SlotKind::stream && slot.zft != nullptr) {
                (void)::zft_shutdown_tx(slot.zft);
                (void)::zft_free(slot.zft);
                slot.zft = nullptr;
            } else if (slot.kind == SlotKind::listener && slot.zftl != nullptr) {
                (void)::zftl_free(slot.zftl);
                slot.zftl = nullptr;
            }
            slot.kind = SlotKind::empty;
        }
        active_handles_.clear();
        free_slots_.clear();

        // 2. Close auxiliary sleep epoll BEFORE freeing stack_ (zf_wait_fd_ is owned by stack_).
        if (sleep_epoll_fd_ >= 0) {
            if (zf_wait_fd_registered_ && zf_wait_fd_ >= 0) {
                (void)::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_DEL, zf_wait_fd_, nullptr);
            }
            if (wake_fd_ >= 0) {
                (void)::epoll_ctl(sleep_epoll_fd_, EPOLL_CTL_DEL, wake_fd_, nullptr);
            }
            (void)::close(sleep_epoll_fd_);
            sleep_epoll_fd_ = -1;
        }
        zf_wait_fd_registered_ = false;
        zf_wait_fd_ = -1;
        wake_fd_ = -1;
        wake_tag_ = nullptr;

        // 3. Free muxer, stack, attributes, and release zf library guard.
        if (muxer_ != nullptr) {
            ::zf_muxer_free(muxer_);
            muxer_ = nullptr;
        }
        if (stack_ != nullptr) {
            (void)::zf_stack_free(stack_);
            stack_ = nullptr;
        }
        if (attr_ != nullptr) {
            ::zf_attr_free(attr_);
            attr_ = nullptr;
        }
        lib_guard_.release();
    }

    ZfLibraryGuard lib_guard_{};
    struct zf_attr* attr_{nullptr};
    struct zf_stack* stack_{nullptr};
    struct zf_muxer_set* muxer_{nullptr};

    int sleep_epoll_fd_{-1};
    int zf_wait_fd_{-1};
    bool zf_wait_fd_registered_{false};
    int zf_wake_sentinel_{0};
    int wake_fd_{-1};
    IoTag* wake_tag_{nullptr};

    IdleStrategy idle_strategy_{IdleStrategy::busy_spin};
    std::uint32_t spin_iters_{10'000};
    std::uint32_t yield_iters_{1'000};
    std::uint64_t idle_count_{0};
    std::size_t scan_cursor_{0};

    std::vector<Slot> slots_;
    std::vector<int> free_slots_;
    std::vector<int> active_handles_;
    std::vector<epoll_event> mux_events_;
    std::vector<epoll_event> sleep_events_;
};

#endif // NIMBLEFIX_ENABLE_TCPDIRECT

} // namespace

Result<std::unique_ptr<IoBackend>> create_tcpdirect_backend(const IoBackendConfig& config) noexcept {
#if defined(NIMBLEFIX_ENABLE_TCPDIRECT)
    try {
        auto backend = std::make_unique<TcpDirectBackend>();
        if (const auto st = backend->init(config); !st.ok()) return st;
        return std::unique_ptr<IoBackend>(std::move(backend));
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
#else
    (void)config;
    return Status{ErrorCode::unsupported};
#endif
}

} // namespace nimblefix::detail
