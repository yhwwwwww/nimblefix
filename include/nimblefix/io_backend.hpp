#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include <nimblefix/status.hpp>

namespace nimblefix {

enum class IoBackendKind : std::uint8_t {
    epoll,      // Default Linux O(1) epoll reactor (zero external dependencies).
    busy_poll,  // Zero-sleep nonblocking poll loop (lowest single/low-session latency).
    io_uring,   // Optional Linux io_uring Proactor (async RECV/SEND + optional SQPOLL; requires liburing).
    tcpdirect,  // Optional Solarflare/AMD TCPDirect (zf) kernel-bypass stack & muxer (requires libonload_zf).
};

enum class IdleStrategy : std::uint8_t {
    sleep,          // Kernel sleep in epoll_wait / io_uring_wait_cqe when idle.
    busy_spin,      // Nonblocking zero-sleep spin with cpu_relax() pause.
    hybrid_backoff, // Spin for idle_spin_iterations, yield for idle_yield_iterations, then sleep.
};

enum class TcpDirectCtpioMode : std::uint8_t {
    default_mode, // Let TCPDirect select the NIC default CTPIO mode.
    ct,           // Cut-through CTPIO ("ct") — lowest TX latency on Solarflare X2/X3 NICs.
    sf,           // Store-and-forward CTPIO ("sf").
    sf_np,        // Store-and-forward without poisoning ("sf-np").
    disabled,     // Disable CTPIO ("no").
};

struct TcpDirectConfig {
    std::string interface{};                        // Solarflare/AMD NIC interface name (e.g. "eth2", "ens1f0").
    TcpDirectCtpioMode ctpio_mode{TcpDirectCtpioMode::default_mode};
    std::uint32_t rx_ring_max{0};                   // 0 = stack default (typically 512..4096).
    std::uint32_t tx_ring_max{0};                   // 0 = stack default.
    std::uint32_t max_tcp_endpoints{0};             // 0 = stack default (typically 64).
    std::uint32_t alt_count{0};                     // Optional TX alternatives count (0 = disabled).
    std::uint32_t reactor_spin_count{1};            // Reactor spin passes per muxer poll (default 1).
    bool tcp_delayed_ack{false};                    // Disable delayed ACK by default for low-latency FIX.
    bool rx_timestamping{false};                    // Optional NIC hardware RX timestamping.
    bool tx_timestamping{false};                    // Optional NIC hardware TX timestamping.
};

struct IoBackendConfig {
    IoBackendKind kind{IoBackendKind::epoll};
    std::uint32_t uring_queue_depth{256};    // SQ/CQ ring depth when kind == io_uring.
    bool uring_sqpoll{false};                // Optional kernel SQPOLL thread (requires privilege or recent kernel).
    std::uint32_t uring_sqpoll_idle_ms{500}; // SQPOLL idle sleep threshold in milliseconds.
    IdleStrategy idle_strategy{IdleStrategy::sleep};
    std::uint32_t idle_spin_iterations{10'000};
    std::uint32_t idle_yield_iterations{1'000};
    bool uring_register_files{true};               // Register active sockets via IORING_REGISTER_FILES + IOSQE_FIXED_FILE.
    std::uint32_t uring_max_registered_files{1024}; // Fixed-file table capacity (falls back to raw fds if full/unsupported).
    TcpDirectConfig tcpdirect_config{};             // TCPDirect stack & NIC attributes when kind == tcpdirect.

    [[nodiscard]] static IoBackendConfig epoll(
        IdleStrategy idle = IdleStrategy::sleep,
        std::uint32_t spin_iters = 10'000,
        std::uint32_t yield_iters = 1'000) noexcept {
        return {IoBackendKind::epoll, 256, false, 500, idle, spin_iters, yield_iters, true, 1024, {}};
    }
    [[nodiscard]] static IoBackendConfig busy_poll() noexcept {
        return {IoBackendKind::busy_poll, 256, false, 500, IdleStrategy::busy_spin, 10'000, 1'000, true, 1024, {}};
    }
    [[nodiscard]] static IoBackendConfig hybrid(
        std::uint32_t spin_iters = 10'000,
        std::uint32_t yield_iters = 1'000) noexcept {
        return {IoBackendKind::epoll, 256, false, 500, IdleStrategy::hybrid_backoff, spin_iters, yield_iters, true, 1024, {}};
    }
    [[nodiscard]] static IoBackendConfig io_uring(
        std::uint32_t queue_depth = 256,
        bool sqpoll = false,
        std::uint32_t sqpoll_idle_ms = 500,
        IdleStrategy idle = IdleStrategy::sleep,
        std::uint32_t spin_iters = 10'000,
        std::uint32_t yield_iters = 1'000,
        bool register_files = true,
        std::uint32_t max_registered_files = 1024) noexcept {
        return {IoBackendKind::io_uring, queue_depth, sqpoll, sqpoll_idle_ms, idle,
                spin_iters, yield_iters, register_files, max_registered_files, {}};
    }
    [[nodiscard]] static IoBackendConfig tcpdirect(
        std::string interface,
        IdleStrategy idle = IdleStrategy::busy_spin,
        TcpDirectCtpioMode ctpio_mode = TcpDirectCtpioMode::default_mode,
        std::uint32_t spin_iters = 10'000,
        std::uint32_t yield_iters = 1'000) noexcept {
        TcpDirectConfig td{};
        td.interface = std::move(interface);
        td.ctpio_mode = ctpio_mode;
        return {IoBackendKind::tcpdirect, 256, false, 500, idle,
                spin_iters, yield_iters, true, 1024, std::move(td)};
    }
};

[[nodiscard]] bool io_uring_available() noexcept;
[[nodiscard]] bool tcpdirect_available() noexcept;

// Pin the calling thread to a specific logical CPU core (Linux pthread_setaffinity_np).
// A negative cpu_core is a no-op returning Status::success().
[[nodiscard]] Status pin_current_thread(int cpu_core) noexcept;

} // namespace nimblefix
