#include <nimblefix/direct_initiator.hpp>
#include <nimblefix/fix44.hpp>
#include <nimblefix/fix44_pruned.hpp>
#include <nimblefix/sharded_engine.hpp>

#include "alloc_audit.hpp"
#include "perf_counters.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace nf = nimblefix;
namespace fix_full = nimblefix::fix44;
namespace fix_pruned = nimblefix::fix44_pruned;

namespace {

inline std::uint64_t now_ns() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

struct Dist {
    double p50_ns{};
    double p99_ns{};
    double p999_ns{};
    double p9999_ns{};
    double max_ns{};
    std::uint64_t allocs{};
};

Dist summarize(std::vector<std::uint64_t>& v, std::uint64_t allocs) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    auto at = [&](double q) -> double {
        const std::size_t idx = static_cast<std::size_t>(q * static_cast<double>(v.size() - 1));
        return static_cast<double>(v[idx]);
    };
    return Dist{at(0.50), at(0.99), at(0.999), at(0.9999), static_cast<double>(v.back()), allocs};
}

void print_ns(std::string_view label, const Dist& d, double rate_per_s, std::string_view unit) {
    std::cout << "  " << std::left << std::setw(44) << label << std::right << std::fixed << std::setprecision(1)
              << " p50=" << std::setw(6) << d.p50_ns << " ns"
              << " | p99=" << std::setw(6) << d.p99_ns << " ns"
              << " | p99.9=" << std::setw(7) << d.p999_ns << " ns"
              << " | p99.99=" << std::setw(8) << d.p9999_ns << " ns"
              << " | " << std::setw(8) << static_cast<std::uint64_t>(rate_per_s) << " " << unit
              << " | allocs=" << d.allocs << "\n";
}

void print_us(std::string_view label, const Dist& d, double rate_per_s, std::string_view unit) {
    std::cout << "  " << std::left << std::setw(44) << label << std::right << std::fixed << std::setprecision(2)
              << " p50=" << std::setw(6) << d.p50_ns / 1000.0 << " us"
              << " | p99=" << std::setw(6) << d.p99_ns / 1000.0 << " us"
              << " | p99.9=" << std::setw(7) << d.p999_ns / 1000.0 << " us"
              << " | p99.99=" << std::setw(8) << d.p9999_ns / 1000.0 << " us"
              << " | " << std::setw(8) << static_cast<std::uint64_t>(rate_per_s) << " " << unit
              << " | allocs=" << d.allocs << "\n";
}

std::uint16_t pick_free_port() {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return 0;
    }
    const std::uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

class InMemTransport {
public:
    [[nodiscard]] nf::Status connect(std::string_view, std::uint16_t) noexcept {
        open_ = true;
        rx_head_ = rx_tail_ = 0;
        return nf::Status::success();
    }
    [[nodiscard]] nf::Status finish_connect() noexcept { return nf::Status::success(); }
    [[nodiscard]] nf::TransportIoResult read(std::span<char> out) noexcept {
        nf::TransportIoResult r{};
        if (!open_) { r.peer_closed = true; return r; }
        const std::size_t avail = rx_tail_ - rx_head_;
        if (avail == 0) { r.would_block = true; return r; }
        const std::size_t n = std::min(avail, out.size());
        std::memcpy(out.data(), rx_.data() + rx_head_, n);
        rx_head_ += n;
        if (rx_head_ == rx_tail_) rx_head_ = rx_tail_ = 0;
        r.bytes = n;
        return r;
    }
    [[nodiscard]] nf::TransportIoResult write(std::span<const char> in) noexcept {
        nf::TransportIoResult r{};
        if (!open_) { r.status = nf::Status{nf::ErrorCode::connection_closed}; return r; }
        const std::size_t n = std::min(in.size(), tx_.size());
        std::memcpy(tx_.data(), in.data(), n);
        last_len_ = n;
        r.bytes = in.size();
        return r;
    }
    void close() noexcept { open_ = false; rx_head_ = rx_tail_ = 0; }
    [[nodiscard]] int native_fd() const noexcept { return -1; }
    [[nodiscard]] bool valid() const noexcept { return open_; }
    [[nodiscard]] bool is_connecting() const noexcept { return false; }

    void feed_rx(std::string_view frame) noexcept {
        if (rx_head_ == rx_tail_) rx_head_ = rx_tail_ = 0;
        const std::size_t n = std::min(frame.size(), rx_.size() - rx_tail_);
        std::memcpy(rx_.data() + rx_tail_, frame.data(), n);
        rx_tail_ += n;
    }
    [[nodiscard]] std::uint8_t sink() const noexcept {
        return last_len_ != 0 ? static_cast<std::uint8_t>(tx_[last_len_ - 1]) : 0;
    }

private:
    bool open_{false};
    std::array<char, 8192> rx_{};
    std::size_t rx_head_{0};
    std::size_t rx_tail_{0};
    std::array<char, 4096> tx_{};
    std::size_t last_len_{0};
};

struct CountHandler {
    std::uint64_t received{};
    [[nodiscard]] nf::Status on_message(const nf::FlatMessageView&, const nf::DeliveryInfo&) noexcept {
        ++received;
        return nf::Status::success();
    }
};

struct FastTcpEchoPeer {
    int listen_fd{-1};
    std::uint16_t port{};
    std::atomic<bool> stop{false};
    std::thread worker;

    bool start() {
        listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd < 0) return false;
        int one = 1;
        ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listen_fd, 8) != 0) {
            ::close(listen_fd);
            listen_fd = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(listen_fd);
            listen_fd = -1;
            return false;
        }
        port = ntohs(addr.sin_port);
        worker = std::thread([this] { run(); });
        return true;
    }

    void finish() {
        stop.store(true, std::memory_order_release);
        if (listen_fd >= 0) {
            ::shutdown(listen_fd, SHUT_RDWR);
            ::close(listen_fd);
            listen_fd = -1;
        }
        if (worker.joinable()) worker.join();
    }

    void run() {
        int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0) return;
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        const int fl = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);

        nf::detail::StaticSessionPrefix prefix{};
        (void)prefix.init(nf::FixVersion::fix44, "SELL", "BUY");
        constexpr std::string_view wt{"20261130-09:30:01.000000000"};

        std::vector<char> rx(131072);
        std::vector<char> tx_batch(131072);
        std::size_t head = 0, tail = 0;
        std::array<nf::FieldView, 64> fields{};
        std::uint64_t out_seq = 1;

        while (!stop.load(std::memory_order_relaxed)) {
            if (tail == rx.size()) {
                const std::size_t rem = tail - head;
                std::memmove(rx.data(), rx.data() + head, rem);
                head = 0;
                tail = rem;
            }
            const ssize_t n = ::recv(fd, rx.data() + tail, rx.size() - tail, 0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
#if defined(__x86_64__)
                    __builtin_ia32_pause();
#endif
                    continue;
                }
                break;
            }
            if (n == 0) break;
            tail += static_cast<std::size_t>(n);
            std::size_t tx_used = 0;

            while (head < tail) {
                nf::FrameView fv{};
                const auto st = nf::inspect_frame({rx.data() + head, tail - head}, fv,
                    fix_pruned::Schema::wire_hints(), nf::CodecLimits{65536, false});
                if (st.code == nf::ErrorCode::need_more) break;
                if (!st.ok()) { ::close(fd); return; }
                head += fv.consumed;

                const std::string_view raw = fv.bytes;
                const char mt = (fv.body_start_offset + 3U < raw.size()) ? raw[fv.body_start_offset + 3U] : '\0';
                if (mt == 'D') {
                    const auto enc = nf::encode_session_stream<fix_pruned::ExecutionReport>(
                        std::span<char>{tx_batch.data() + tx_used, tx_batch.size() - tx_used},
                        prefix, out_seq++, wt, std::nullopt,
                        [](auto& w) noexcept {
                            w.order_id("ORDER-1").cl_ord_id("ORD-000001").exec_id("EXEC-1")
                             .exec_type('0').ord_status('0').symbol("AAPL").side('1')
                             .order_qty(nf::Decimal{100, 0}).leaves_qty(nf::Decimal{100, 0})
                             .cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
                        });
                    if (enc.ok()) tx_used += enc.value();
                } else {
                    nf::FlatMessageView msg{};
                    if (!nf::parse_flat_verified(fv, fields, msg).ok()) break;
                    const auto mtf = msg.find_unique(35);
                    if (!mtf.ok()) continue;
                    nf::SessionHeader h{"SELL", "BUY", out_seq++, wt};
                    if (mtf.value().value == "A") {
                        auto l = nf::message<"A">().set<98>(0).set<108>(60);
                        auto r = nf::encode_fix(l, h, std::span<char>{tx_batch.data() + tx_used, tx_batch.size() - tx_used});
                        if (r.ok()) tx_used += r.value();
                    } else if (mtf.value().value == "5") {
                        auto l = nf::message<"5">();
                        auto r = nf::encode_fix(l, h, std::span<char>{tx_batch.data() + tx_used, tx_batch.size() - tx_used});
                        if (r.ok()) (void)::send(fd, tx_batch.data(), tx_used + r.value(), MSG_NOSIGNAL);
                        ::close(fd);
                        return;
                    }
                }
            }
            if (head == tail) head = tail = 0;
            std::size_t sent = 0;
            while (sent < tx_used) {
                const ssize_t w = ::send(fd, tx_batch.data() + sent, tx_used - sent, MSG_NOSIGNAL);
                if (w > 0) sent += static_cast<std::size_t>(w);
                else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
                else { ::close(fd); return; }
            }
        }
        ::close(fd);
    }
};

// ---------------------------------------------------------------------------
// Suite 1: Schema & Wire Ceiling (Full 912-Field FIX44 vs Log-Pruned + No-CheckSum + Nanos)
// ---------------------------------------------------------------------------
template <class SchemaT, class OrderT, class OrderViewT>
bool bench_parse_validate_variant(std::string_view label, bool verify_csum,
                                  std::size_t warmup, std::size_t samples) {
    constexpr std::string_view wt{"20261130-09:30:01.123456789"};
    std::array<char, 512> wire{};
    nf::SessionHeader hdr{"BUY", "SELL", 2, wt};
    const auto enc = nf::encode_stream<OrderT>(hdr, wire, [&](auto& w) noexcept {
        w.cl_ord_id("ORD-000001").symbol("AAPL").side('1').transact_time(wt)
         .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2})
         .no_party_i_ds(1, [](auto& g) noexcept {
             g.entry().party_id("CLIENT1").party_id_source('D').party_role(1);
         });
    });
    if (!enc.ok()) return false;
    const std::string_view raw{wire.data(), enc.value()};

    std::array<nf::FieldView, 64> scratch{};
    nf::detail::ParsedFieldIndex pindex{};
    volatile std::uint64_t sink = 0;

    auto step = [&]() noexcept -> bool {
        nf::FrameView fv{};
        if (!nf::inspect_frame(raw, fv, SchemaT::wire_hints(), nf::CodecLimits{4096, verify_csum}).ok())
            return false;
        nf::FlatMessageView mv{};
        if (!nf::parse_flat_verified(fv, scratch, mv, SchemaT::wire_hints()).ok()) return false;
        mv.bind_index(&pindex);
        if (!nf::validate_schema_message(SchemaT::descriptor(), mv, nf::ValidationLevel::strict).ok())
            return false;
        const OrderViewT v = mv.as<OrderT>();
        const auto cid = v.cl_ord_id();
        const auto sym = v.symbol();
        const auto side = v.side();
        const auto qty = v.order_qty();
        const auto px = v.price();
        const auto grp = v.no_party_i_ds();
        if (!cid.ok() || !sym.ok() || !side.ok() || !qty.ok() || !px.ok() || !grp.ok()) return false;
        std::size_t p_len = 0;
        for (const auto& entry : grp.value()) {
            const auto pid = entry.template get<448>();
            if (pid.ok()) p_len += pid.value().size();
        }
        sink += cid.value().size() + sym.value().size() + static_cast<std::uint64_t>(side.value()) +
                static_cast<std::uint64_t>(qty.value().coefficient()) +
                static_cast<std::uint64_t>(px.value().coefficient()) + p_len;
        return true;
    };

    for (std::size_t i = 0; i < warmup; ++i) {
        if (!step()) return false;
    }
    std::vector<std::uint64_t> lats;
    lats.reserve(samples);
    nf::bench_audit::reset();
    nf::bench_audit::enable();
    const std::uint64_t t_wall0 = now_ns();
    for (std::size_t i = 0; i < samples; ++i) {
        const std::uint64_t t0 = now_ns();
        const bool ok = step();
        const std::uint64_t t1 = now_ns();
        if (!ok) { nf::bench_audit::disable(); return false; }
        lats.push_back(t1 - t0);
    }
    const std::uint64_t wall = now_ns() - t_wall0;
    nf::bench_audit::disable();
    (void)sink;

    const auto d = summarize(lats, nf::bench_audit::calls());
    print_ns(label, d, (static_cast<double>(samples) * 1e9) / static_cast<double>(wall), "msgs/s");
    return true;
}

template <class SchemaT, class OrderT, class ErT>
bool bench_pre_tcp_session_variant(std::string_view label, bool verify_csum,
                                   nf::TimestampPrecision prec, std::size_t warmup, std::size_t samples) {
    char pat[] = "/tmp/nimblefix-chron-ceil-XXXXXX";
    char* raw_dir = ::mkdtemp(pat);
    if (!raw_dir) return false;
    std::string dir{raw_dir};

    nf::DirectInitiatorConfig cfg{};
    cfg.host = "in-memory";
    cfg.port = 0;
    cfg.storage_directory = dir;
    cfg.local_comp_id = "BUY";
    cfg.remote_comp_id = "SELL";
    cfg.verify_checksum = verify_csum;
    cfg.timestamp_precision = prec;
    cfg.journal_async_maintenance = true;
    cfg.journal_capacity_bytes = 64U * 1024U * 1024U;
    cfg.journal_segment_bytes = 4U * 1024U * 1024U;
    cfg.journal_max_records = 262'144;

    auto opened = nf::DirectInitiator<SchemaT, CountHandler, InMemTransport>::open(std::move(cfg));
    if (!opened.ok()) { std::filesystem::remove_all(dir); return false; }
    auto init = std::move(opened).value();
    if (!init.connect().ok()) { std::filesystem::remove_all(dir); return false; }

    constexpr std::string_view wt{"20261130-09:30:01.123456789"};
    nf::detail::StaticSessionPrefix peer_prefix{};
    (void)peer_prefix.init(nf::FixVersion::fix44, "SELL", "BUY");
    std::array<char, 512> peer_buf{};
    std::uint64_t peer_seq = 1;
    {
        auto logon = nf::message<"A">().set<98>(0).set<108>(60);
        auto enc = nf::encode_fix(logon, nf::SessionHeader{"SELL", "BUY", peer_seq++, wt}, peer_buf);
        if (!enc.ok()) { std::filesystem::remove_all(dir); return false; }
        init.transport().feed_rx({peer_buf.data(), enc.value()});
        if (!init.poll_once(1, wt).ok() || !init.is_active()) {
            std::filesystem::remove_all(dir);
            return false;
        }
    }

    auto feed_er = [&]() noexcept -> bool {
        const auto enc = nf::encode_session_stream<ErT>(peer_buf, peer_prefix, peer_seq++, wt, std::nullopt,
            [](auto& w) noexcept {
                w.order_id("ORDER-1").cl_ord_id("ORD-000001").exec_id("EXEC-1")
                 .exec_type('0').ord_status('0').symbol("AAPL").side('1')
                 .order_qty(nf::Decimal{100, 0}).leaves_qty(nf::Decimal{100, 0})
                 .cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
            });
        if (!enc.ok()) return false;
        init.transport().feed_rx({peer_buf.data(), enc.value()});
        return true;
    };

    auto write_ord = [&](auto& w) noexcept {
        w.cl_ord_id("ORD-000001").symbol("AAPL").side('1').transact_time(wt)
         .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2})
         .no_party_i_ds(1, [](auto& g) noexcept {
             g.entry().party_id("CLIENT1").party_id_source('D').party_role(1);
         });
    };

    for (std::size_t i = 0; i < warmup; ++i) {
        if (!init.template send_stream<OrderT>(write_ord, 2 + i, wt).ok()) { std::filesystem::remove_all(dir); return false; }
        if (!feed_er() || !init.poll_once(2 + i, wt).ok()) { std::filesystem::remove_all(dir); return false; }
    }

    std::vector<std::uint64_t> rtts;
    rtts.reserve(samples);
    std::uint64_t allocs = 0;
    for (std::size_t i = 0; i < samples; ++i) {
        if (!feed_er()) { std::filesystem::remove_all(dir); return false; }
        const auto expected = init.handler().received + 1;
        nf::bench_audit::reset();
        nf::bench_audit::enable();
        const std::uint64_t t0 = now_ns();
        const auto s1 = init.template send_stream<OrderT>(write_ord, 10000 + i, wt);
        const auto s2 = init.poll_once(10000 + i, wt);
        const std::uint64_t t1 = now_ns();
        nf::bench_audit::disable();
        allocs += nf::bench_audit::calls();
        if (!s1.ok() || !s2.ok() || init.handler().received != expected) {
            std::filesystem::remove_all(dir);
            return false;
        }
        rtts.push_back(t1 - t0);
    }
    (void)init.flush_maintenance();
    const volatile std::uint8_t sink = init.transport().sink();
    (void)sink;
    std::filesystem::remove_all(dir);

    const auto d = summarize(rtts, allocs);
    const double sum_ns = static_cast<double>(std::accumulate(rtts.begin(), rtts.end(), std::uint64_t{0}));
    print_ns(label, d, (static_cast<double>(samples) * 1e9) / std::max(1.0, sum_ns), "rt/s");
    return true;
}

bool run_suite1_ceiling(std::size_t warmup, std::size_t samples) {
    std::cout << "\n=== Suite 1: Schema Pruning (--from-fix-log) & Wire Ceiling (" << samples << " samples) ===\n";
    std::cout << "  [1A] Standalone Parse + Strict Schema Validate + Typed View (NewOrderSingle + NoPartyIDs[1]):\n";
    if (!bench_parse_validate_variant<fix_full::Schema, fix_full::NewOrderSingle, fix_full::NewOrderSingleView>(
            "Full 912-Field FIX44.xml (csum=ON)", true, warmup, samples)) return false;
    if (!bench_parse_validate_variant<fix_pruned::Schema, fix_pruned::NewOrderSingle, fix_pruned::NewOrderSingleView>(
            "Log-Pruned FIX44 (csum=ON)", true, warmup, samples)) return false;
    if (!bench_parse_validate_variant<fix_pruned::Schema, fix_pruned::NewOrderSingle, fix_pruned::NewOrderSingleView>(
            "Log-Pruned FIX44 (csum=OFF, ns)", false, warmup, samples)) return false;

    std::cout << "  [1B] Full Session Round-Trip (DirectInitiator Outbound + Inbound + v2 mmap Journal):\n";
    if (!bench_pre_tcp_session_variant<fix_full::Schema, fix_full::NewOrderSingle, fix_full::ExecutionReport>(
            "Full 912-Field FIX44.xml (csum=ON, ms)", true, nf::TimestampPrecision::milliseconds, warmup, samples)) return false;
    if (!bench_pre_tcp_session_variant<fix_pruned::Schema, fix_pruned::NewOrderSingle, fix_pruned::ExecutionReport>(
            "Log-Pruned FIX44 (csum=ON, ns)", true, nf::TimestampPrecision::nanoseconds, warmup, samples)) return false;
    if (!bench_pre_tcp_session_variant<fix_pruned::Schema, fix_pruned::NewOrderSingle, fix_pruned::ExecutionReport>(
            "Log-Pruned FIX44 (csum=OFF, ns)", false, nf::TimestampPrecision::nanoseconds, warmup, samples)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Suite 2: Raw Non-Blocking TCP Baseline Subtraction
// ---------------------------------------------------------------------------
bool run_suite2_raw_tcp_subtraction(std::size_t warmup, std::size_t samples) {
    std::cout << "\n=== Suite 2: Raw Non-Blocking TCP Loopback Baseline Subtraction (" << samples << " samples) ===\n";
    Dist raw_d{};
    {
        int lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (lfd < 0) return false;
        int one = 1;
        ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(lfd, 4) != 0) {
            ::close(lfd);
            return false;
        }
        socklen_t len = sizeof(addr);
        (void)::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &len);

        constexpr std::size_t kReq = 180, kRep = 200;
        std::thread srv([lfd] {
            int fd = ::accept(lfd, nullptr, nullptr);
            if (fd < 0) return;
            int nd = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
            const int fl = ::fcntl(fd, F_GETFL, 0);
            ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            std::array<char, kReq> rx{};
            std::array<char, kRep> tx{};
            tx.fill('A');
            while (true) {
                std::size_t got = 0;
                while (got < kReq) {
                    const ssize_t n = ::recv(fd, rx.data() + got, kReq - got, 0);
                    if (n > 0) got += static_cast<std::size_t>(n);
                    else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
#if defined(__x86_64__)
                        __builtin_ia32_pause();
#endif
                        continue;
                    } else { ::close(fd); return; }
                }
                std::size_t sent = 0;
                while (sent < kRep) {
                    const ssize_t w = ::send(fd, tx.data() + sent, kRep - sent, MSG_NOSIGNAL);
                    if (w > 0) sent += static_cast<std::size_t>(w);
                    else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
                    else { ::close(fd); return; }
                }
            }
        });

        int cli = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (cli < 0 || ::connect(cli, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            if (cli >= 0) ::close(cli);
            ::shutdown(lfd, SHUT_RDWR);
            ::close(lfd);
            srv.join();
            return false;
        }
        ::setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        const int fl = ::fcntl(cli, F_GETFL, 0);
        ::fcntl(cli, F_SETFL, fl | O_NONBLOCK);

        std::array<char, kReq> req{};
        req.fill('O');
        std::array<char, kRep> rep{};
        auto step = [&]() noexcept -> bool {
            std::size_t sent = 0;
            while (sent < kReq) {
                const ssize_t w = ::send(cli, req.data() + sent, kReq - sent, MSG_NOSIGNAL);
                if (w > 0) sent += static_cast<std::size_t>(w);
                else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
                else return false;
            }
            std::size_t got = 0;
            while (got < kRep) {
                const ssize_t n = ::recv(cli, rep.data() + got, kRep - got, 0);
                if (n > 0) got += static_cast<std::size_t>(n);
                else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
#if defined(__x86_64__)
                    __builtin_ia32_pause();
#endif
                    continue;
                } else return false;
            }
            return true;
        };
        for (std::size_t i = 0; i < warmup; ++i) if (!step()) break;
        std::vector<std::uint64_t> lats;
        lats.reserve(samples);
        const std::uint64_t tw0 = now_ns();
        for (std::size_t i = 0; i < samples; ++i) {
            const std::uint64_t t0 = now_ns();
            if (!step()) break;
            lats.push_back(now_ns() - t0);
        }
        const std::uint64_t tw = now_ns() - tw0;
        ::close(cli);
        ::shutdown(lfd, SHUT_RDWR);
        ::close(lfd);
        srv.join();
        raw_d = summarize(lats, 0);
        print_us("Raw Non-Blocking TCP Echo (180B->200B)", raw_d,
                 (static_cast<double>(lats.size()) * 1e9) / static_cast<double>(tw), "rt/s");
    }

    char pat[] = "/tmp/nimblefix-chron-tcp-XXXXXX";
    char* raw_dir = ::mkdtemp(pat);
    if (!raw_dir) return false;
    std::string dir{raw_dir};

    FastTcpEchoPeer peer;
    if (!peer.start()) { std::filesystem::remove_all(dir); return false; }

    nf::DirectInitiatorConfig cfg{};
    cfg.host = "127.0.0.1";
    cfg.port = peer.port;
    cfg.storage_directory = dir;
    cfg.local_comp_id = "BUY";
    cfg.remote_comp_id = "SELL";
    cfg.verify_checksum = false;
    cfg.timestamp_precision = nf::TimestampPrecision::nanoseconds;
    cfg.journal_async_maintenance = true;
    cfg.journal_capacity_bytes = 64U * 1024U * 1024U;
    cfg.journal_segment_bytes = 4U * 1024U * 1024U;
    cfg.journal_max_records = 262'144;

    auto opened = nf::DirectInitiator<fix_pruned::Schema, CountHandler>::open(std::move(cfg));
    if (!opened.ok()) { peer.finish(); std::filesystem::remove_all(dir); return false; }
    auto init = std::move(opened).value();
    if (!init.connect().ok()) { peer.finish(); std::filesystem::remove_all(dir); return false; }
    while (!init.is_active()) {
        if (!init.poll_once().ok()) { peer.finish(); std::filesystem::remove_all(dir); return false; }
    }

    constexpr std::string_view wt{"20261130-09:30:01.000000000"};
    auto write_ord = [&](auto& w) noexcept {
        w.cl_ord_id("ORD-000001").symbol("AAPL").side('1').transact_time(wt)
         .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2})
         .no_party_i_ds(1, [](auto& g) noexcept {
             g.entry().party_id("CLIENT1").party_id_source('D').party_role(1);
         });
    };

    for (std::size_t i = 0; i < warmup; ++i) {
        const auto tgt = init.handler().received + 1;
        if (!init.send_stream<fix_pruned::NewOrderSingle>(write_ord).ok()) break;
        while (init.handler().received < tgt) (void)init.poll_once();
    }

    std::vector<std::uint64_t> rtts;
    rtts.reserve(samples);
    nf::bench_audit::reset();
    const std::uint64_t tw0 = now_ns();
    for (std::size_t i = 0; i < samples; ++i) {
        const auto tgt = init.handler().received + 1;
        nf::bench_audit::enable();
        const std::uint64_t t0 = now_ns();
        if (!init.send_stream<fix_pruned::NewOrderSingle>(write_ord).ok()) { nf::bench_audit::disable(); break; }
        while (init.handler().received < tgt) {
            if (!init.poll_once().ok()) break;
        }
        const std::uint64_t t1 = now_ns();
        nf::bench_audit::disable();
        rtts.push_back(t1 - t0);
    }
    const std::uint64_t tw = now_ns() - tw0;
    const std::uint64_t allocs = nf::bench_audit::calls();
    (void)init.logout("done");
    for (int i = 0; i < 100 && init.valid_transport(); ++i) (void)init.poll_once();
    (void)init.flush_maintenance();
    peer.finish();
    std::filesystem::remove_all(dir);

    const auto fix_d = summarize(rtts, allocs);
    print_us("DirectInitiator<Pruned> TCP Ping-Pong", fix_d,
             (static_cast<double>(rtts.size()) * 1e9) / static_cast<double>(tw), "rt/s");
    std::cout << "  -> Net FIX Wire+Journal+Peer Overhead (p50): " << std::fixed << std::setprecision(3)
              << std::max(0.0, (fix_d.p50_ns - raw_d.p50_ns) / 1000.0) << " us ("
              << std::setprecision(1) << std::max(0.0, fix_d.p50_ns - raw_d.p50_ns) << " ns over Raw TCP)\n";
    return true;
}

template <std::size_t I>
[[gnu::noinline]] std::uint64_t icache_stage(std::uint64_t x) noexcept {
    x ^= (x << ((I % 13U) + 1U)) + (0x9e3779b97f4a7c15ULL ^ (I * 0x10001ULL));
    if ((x & (1ULL << (I % 7U))) != 0ULL) x = (x >> 3U) ^ (I * 2654435761ULL);
    else x = (x * 6364136223846793005ULL) + I;
    x ^= (x >> ((I % 11U) + 1U));
    if constexpr (I + 1U < 256U) return icache_stage<I + 1U>(x);
    else return x;
}

// ---------------------------------------------------------------------------
// Suite 3: Cold-Cache Sparse-Arrival vs Dry-Run Warmup (with PMU PerfCounters)
// ---------------------------------------------------------------------------
bool run_suite3_cold_cache_warmup() {
    constexpr std::size_t sparse_samples = 400;
    std::cout << "\n=== Suite 3: Cold-Cache Sparse-Arrival vs warmup_stream/warmup_inbound ("
              << sparse_samples << " sparse orders, L1i/L1d/L2/BTB pollution) ===\n";

    // Preallocate 8 MiB pollution working set outside measured windows.
    std::vector<std::uint64_t> thrash(1024U * 1024U, 0x9e3779b97f4a7c15ULL);
    volatile std::uint64_t thrash_sink = 0;
    auto pollute_cpu = [&](std::uint64_t seed) noexcept {
        std::uint64_t x = seed ^ 0xbf58476d1ce4e5b9ULL;
        std::uint64_t acc = 0;
        // 1) 256 distinct non-inlined functions to evict L1i + ITLB + BTB entries.
        for (int pass = 0; pass < 4; ++pass) {
            acc ^= icache_stage<0>(x + static_cast<std::uint64_t>(pass));
        }
        // 2) Strided 64-byte cache-line sweep across 8 MiB + data-dependent branches to flush L1d/L2/BTB.
        for (std::size_t idx = 0; idx < thrash.size(); idx += 8U) {
            x ^= x << 13U;
            x ^= x >> 7U;
            x ^= x << 17U;
            thrash[idx] ^= x;
            if ((x & 3ULL) == 0ULL) acc += thrash[idx];
            else if ((x & 3ULL) == 1ULL) acc ^= (thrash[idx] >> 3U);
            else if ((x & 3ULL) == 2ULL) acc -= (thrash[idx] << 1U);
            else acc += (x ^ idx);
        }
        thrash_sink += acc;
    };

    auto run_mode = [&](bool use_warmup, std::string_view label, Dist& out_d) -> bool {
        char pat[] = "/tmp/nimblefix-chron-cold-XXXXXX";
        char* raw_dir = ::mkdtemp(pat);
        if (!raw_dir) return false;
        std::string dir{raw_dir};

        nf::DirectInitiatorConfig cfg{};
        cfg.host = "in-memory";
        cfg.port = 0;
        cfg.storage_directory = dir;
        cfg.local_comp_id = "BUY";
        cfg.remote_comp_id = "SELL";
        cfg.journal_async_maintenance = true;
        cfg.journal_capacity_bytes = 16U * 1024U * 1024U;
        cfg.journal_segment_bytes = 4U * 1024U * 1024U;
        cfg.journal_max_records = 65'536;

        auto opened = nf::DirectInitiator<fix_pruned::Schema, CountHandler, InMemTransport>::open(std::move(cfg));
        if (!opened.ok()) { std::filesystem::remove_all(dir); return false; }
        auto init = std::move(opened).value();
        if (!init.connect().ok()) { std::filesystem::remove_all(dir); return false; }

        constexpr std::string_view wt{"20261130-09:30:01.000"};
        nf::detail::StaticSessionPrefix peer_prefix{};
        (void)peer_prefix.init(nf::FixVersion::fix44, "SELL", "BUY");
        std::array<char, 512> peer_buf{};
        std::uint64_t peer_seq = 1;
        {
            auto logon = nf::message<"A">().set<98>(0).set<108>(60);
            auto enc = nf::encode_fix(logon, nf::SessionHeader{"SELL", "BUY", peer_seq++, wt}, peer_buf);
            init.transport().feed_rx({peer_buf.data(), enc.value()});
            if (!init.poll_once(1, wt).ok() || !init.is_active()) {
                std::filesystem::remove_all(dir);
                return false;
            }
        }

        std::array<char, 512> warm_er_buf{};
        const auto warm_er_len = nf::encode_session_stream<fix_pruned::ExecutionReport>(
            warm_er_buf, peer_prefix, 999999, wt, std::nullopt,
            [](auto& w) noexcept {
                w.order_id("ORDER-1").cl_ord_id("ORD-000001").exec_id("EXEC-1")
                 .exec_type('0').ord_status('0').symbol("AAPL").side('1')
                 .order_qty(nf::Decimal{100, 0}).leaves_qty(nf::Decimal{100, 0})
                 .cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
            }).value();
        const std::string_view warm_er_frame{warm_er_buf.data(), warm_er_len};

        auto write_ord = [&](auto& w) noexcept {
            w.cl_ord_id("ORD-000001").symbol("AAPL").side('1').transact_time(wt)
             .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2})
             .no_party_i_ds(1, [](auto& g) noexcept {
                 g.entry().party_id("CLIENT1").party_id_source('D').party_role(1);
             });
        };

        std::vector<std::uint64_t> lats;
        lats.reserve(sparse_samples);
        std::uint64_t allocs = 0;
        nf_bench::PerfCounters pmu;
        pmu.start();
        pmu.pause();

        for (std::size_t i = 0; i < sparse_samples; ++i) {
            const auto enc = nf::encode_session_stream<fix_pruned::ExecutionReport>(
                peer_buf, peer_prefix, peer_seq++, wt, std::nullopt,
                [](auto& w) noexcept {
                    w.order_id("ORDER-1").cl_ord_id("ORD-000001").exec_id("EXEC-1")
                     .exec_type('0').ord_status('0').symbol("AAPL").side('1')
                     .order_qty(nf::Decimal{100, 0}).leaves_qty(nf::Decimal{100, 0})
                     .cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
                });
            init.transport().feed_rx({peer_buf.data(), enc.value()});

            pollute_cpu(i + 1U);

            if (use_warmup) {
                nf::bench_audit::reset();
                nf::bench_audit::enable();
                // Keep outbound & inbound code/LUTs/branch-predictors warm with zero side effects.
                (void)init.warmup_stream<fix_pruned::NewOrderSingle>(write_ord, wt);
                (void)init.warmup_inbound(warm_er_frame);
                nf::bench_audit::disable();
                allocs += nf::bench_audit::calls();
            }

            nf::bench_audit::reset();
            nf::bench_audit::enable();
            pmu.resume();
            const std::uint64_t t0 = now_ns();
            const auto s1 = init.send_stream<fix_pruned::NewOrderSingle>(write_ord, 10 + i, wt);
            const auto s2 = init.poll_once(10 + i, wt);
            const std::uint64_t t1 = now_ns();
            pmu.pause();
            nf::bench_audit::disable();
            allocs += nf::bench_audit::calls();
            if (!s1.ok() || !s2.ok()) { std::filesystem::remove_all(dir); return false; }
            lats.push_back(t1 - t0);
        }
        pmu.stop();
        (void)init.flush_maintenance();
        std::filesystem::remove_all(dir);

        out_d = summarize(lats, allocs);
        const double sum_ns = static_cast<double>(std::accumulate(lats.begin(), lats.end(), std::uint64_t{0}));
        print_ns(label, out_d, (static_cast<double>(sparse_samples) * 1e9) / std::max(1.0, sum_ns), "rt/s");
        const std::string pmu_json = pmu.json();
        if (pmu_json.find("\"available\":true") != std::string::npos) {
            std::cout << "    PMU: " << pmu_json << "\n";
        }
        return true;
    };

    Dist cold_d{}, warm_d{};
    if (!run_mode(false, "Sparse Arrival (Cold L1/L2/BTB)", cold_d)) return false;
    if (!run_mode(true, "Sparse Arrival (After warmup_stream)", warm_d)) return false;
    (void)thrash_sink;
    if (warm_d.p50_ns > 0.0) {
        std::cout << "  -> Warmup Latency Reduction: p50 " << std::fixed << std::setprecision(2)
                  << (cold_d.p50_ns / warm_d.p50_ns) << "x faster ("
                  << std::setprecision(0) << cold_d.p50_ns << " ns -> " << warm_d.p50_ns
                  << " ns), p99 " << std::setprecision(2) << (cold_d.p99_ns / std::max(1.0, warm_d.p99_ns))
                  << "x faster\n";
    }
    return true;
}

// ---------------------------------------------------------------------------
// Suite 4: Chronicle-Parity Paced 40,000 orders/sec Open-Loop Single-Session TCP
// ---------------------------------------------------------------------------
bool run_suite4_paced_40k() {
    constexpr std::size_t warmup = 2'000;
    constexpr std::size_t samples = 20'000;
    constexpr std::uint64_t interval_ns = 25'000ULL; // 40,000 orders/sec (80,000 wire msgs/sec)
    std::cout << "\n=== Suite 4: Paced Open-Loop 40,000 orders/s (80k wire msgs/s) Single-Session TCP ("
              << samples << " orders, CO-free scheduled->recv) ===\n";

    char pat[] = "/tmp/nimblefix-chron-40k-XXXXXX";
    char* raw_dir = ::mkdtemp(pat);
    if (!raw_dir) return false;
    std::string dir{raw_dir};

    FastTcpEchoPeer peer;
    if (!peer.start()) { std::filesystem::remove_all(dir); return false; }

    nf::DirectInitiatorConfig cfg{};
    cfg.host = "127.0.0.1";
    cfg.port = peer.port;
    cfg.storage_directory = dir;
    cfg.local_comp_id = "BUY";
    cfg.remote_comp_id = "SELL";
    cfg.verify_checksum = false;
    cfg.timestamp_precision = nf::TimestampPrecision::nanoseconds;
    cfg.journal_async_maintenance = true;
    cfg.journal_capacity_bytes = 64U * 1024U * 1024U;
    cfg.journal_segment_bytes = 4U * 1024U * 1024U;
    cfg.journal_max_records = 262'144;

    auto opened = nf::DirectInitiator<fix_pruned::Schema, CountHandler>::open(std::move(cfg));
    if (!opened.ok()) { peer.finish(); std::filesystem::remove_all(dir); return false; }
    auto init = std::move(opened).value();
    if (!init.connect().ok()) { peer.finish(); std::filesystem::remove_all(dir); return false; }
    while (!init.is_active()) {
        if (!init.poll_once().ok()) { peer.finish(); std::filesystem::remove_all(dir); return false; }
    }

    constexpr std::string_view wt{"20261130-09:30:01.000000000"};
    auto write_ord = [&](auto& w) noexcept {
        w.cl_ord_id("ORD-000001").symbol("AAPL").side('1').transact_time(wt)
         .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2})
         .no_party_i_ds(1, [](auto& g) noexcept {
             g.entry().party_id("CLIENT1").party_id_source('D').party_role(1);
         });
    };

    for (std::size_t i = 0; i < warmup; ++i) {
        const auto tgt = init.handler().received + 1;
        (void)init.send_stream<fix_pruned::NewOrderSingle>(write_ord);
        while (init.handler().received < tgt) (void)init.poll_once();
    }

    std::vector<std::uint64_t> sched_times(samples, 0);
    std::vector<std::uint64_t> co_free_rtts;
    co_free_rtts.reserve(samples);

    const std::uint64_t base_rx = init.handler().received;
    std::size_t sent = 0;
    std::size_t reaped = 0;
    nf::bench_audit::reset();
    nf::bench_audit::enable();
    const std::uint64_t start_ns = now_ns();

    while (reaped < samples) {
        const std::uint64_t now = now_ns();
        while (sent < samples && now >= start_ns + sent * interval_ns) {
            const std::uint64_t sched = start_ns + sent * interval_ns;
            if (!init.send_stream<fix_pruned::NewOrderSingle>(write_ord).ok()) break;
            sched_times[sent] = sched;
            ++sent;
        }
        if (!init.poll_once().ok()) {
            nf::bench_audit::disable();
            peer.finish();
            std::filesystem::remove_all(dir);
            return false;
        }
        const std::size_t done_now = static_cast<std::size_t>(init.handler().received - base_rx);
        if (done_now > reaped) {
            const std::uint64_t r_ns = now_ns();
            while (reaped < done_now && reaped < samples) {
                co_free_rtts.push_back(r_ns >= sched_times[reaped] ? (r_ns - sched_times[reaped]) : 0ULL);
                ++reaped;
            }
        }
    }
    const std::uint64_t wall_ns = now_ns() - start_ns;
    nf::bench_audit::disable();
    const std::uint64_t allocs = nf::bench_audit::calls();

    (void)init.logout("done");
    for (int i = 0; i < 100 && init.valid_transport(); ++i) (void)init.poll_once();
    (void)init.flush_maintenance();
    peer.finish();
    std::filesystem::remove_all(dir);

    const auto d = summarize(co_free_rtts, allocs);
    const double ord_rate = (static_cast<double>(samples) * 1e9) / static_cast<double>(wall_ns);
    print_us("Paced 40k ord/s (CO-Free t_sched->recv)", d, ord_rate, "ord/s");
    return true;
}

// ---------------------------------------------------------------------------
// Suite 5: 200 Concurrent Active Sessions & Multi-Shard >1M wire msgs/s
// ---------------------------------------------------------------------------
bool send_all_blocking(int fd, std::string_view data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t w = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (w > 0) off += static_cast<std::size_t>(w);
        else if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{fd, POLLOUT, 0};
            (void)::poll(&pfd, 1, 5);
        } else return false;
    }
    return true;
}

bool recv_one_fix_frame(int fd, std::vector<char>& rx, std::size_t& head, std::size_t& tail) {
    while (true) {
        if (head < tail) {
            nf::FrameView fv{};
            const auto st = nf::inspect_frame({rx.data() + head, tail - head}, fv,
                fix_pruned::Schema::wire_hints(), nf::CodecLimits{65536, false});
            if (st.ok()) {
                head += fv.consumed;
                if (head == tail) head = tail = 0;
                return true;
            }
            if (st.code != nf::ErrorCode::need_more) return false;
        }
        if (tail == rx.size()) {
            const std::size_t rem = tail - head;
            std::memmove(rx.data(), rx.data() + head, rem);
            head = 0;
            tail = rem;
        }
        const ssize_t n = ::recv(fd, rx.data() + tail, rx.size() - tail, 0);
        if (n > 0) tail += static_cast<std::size_t>(n);
        else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{fd, POLLIN, 0};
            (void)::poll(&pfd, 1, 5);
        } else return false;
    }
}

bool run_suite5_high_concurrency_and_throughput() {
    std::cout << "\n=== Suite 5: 200 Concurrent Active Sessions & Multi-Shard >1M msgs/s Scaling ===\n";

    // 5A: 200 Concurrent Active FIX 4.4 Sessions on 1 Shared Port
    {
        constexpr std::size_t kSessions = 200;
        constexpr std::size_t kShards = 4;
        constexpr std::size_t kOrdersPerSess = 80;
        constexpr std::size_t kClientThreads = 8;

        char pat[] = "/tmp/nimblefix-chron-200s-XXXXXX";
        char* raw_dir = ::mkdtemp(pat);
        if (!raw_dir) return false;
        std::string dir{raw_dir};

        const std::uint16_t port = pick_free_port();
        if (port == 0) { std::filesystem::remove_all(dir); return false; }

        const unsigned hw = std::max(1U, std::thread::hardware_concurrency());
        nf::ShardedEngineConfig scfg{};
        scfg.shard_count = kShards;
        for (std::size_t i = 0; i < kShards; ++i) scfg.cpu_cores.push_back(static_cast<int>(i % hw));
        scfg.base.storage.directory = dir;
        scfg.base.storage.journal_capacity_bytes = 2U * 1024U * 1024U;
        scfg.base.storage.segment_bytes = 512U * 1024U;
        scfg.base.storage.journal_max_records = 8'192;
        scfg.base.storage.async_maintenance = true;
        scfg.base.max_sessions = kSessions + 16;
        scfg.base.max_pending_connections = kSessions + 16;
        scfg.base.heartbeat_ms = 60'000;
        scfg.base.io_backend = nf::IoBackendConfig::hybrid();

        auto created = nf::ShardedEngine<fix_pruned::Schema, nf::Inline>::create(scfg);
        if (!created.ok()) {
            std::cerr << "5A create failed: " << created.status().message() << "\n";
            std::filesystem::remove_all(dir);
            return false;
        }
        auto engine = std::move(created).value();
        if (!engine.add_listener({"main", {"127.0.0.1", 0}, 512}).ok()) {
            std::cerr << "5A add_listener failed\n";
            std::filesystem::remove_all(dir);
            return false;
        }
        for (std::size_t s = 0; s < kSessions; ++s) {
            nf::AcceptorConfig ac{};
            ac.name = "s-" + std::to_string(s);
            ac.listener = "main";
            ac.local_comp_id = "SELL";
            ac.remote_comp_id = "BUY-" + std::to_string(s);
            ac.settings.verify_checksum = false;
            if (!engine.add_acceptor(ac).ok()) {
                std::cerr << "5A add_acceptor failed at s=" << s << "\n";
                std::filesystem::remove_all(dir);
                return false;
            }
        }
        (void)engine.ignore<fix_pruned::ExecutionReport>("outbound");
        (void)engine.ignore<fix_pruned::OrderCancelRequest>("unused");
        (void)engine.ignore<fix_pruned::OrderCancelReject>("unused");
        (void)engine.on<fix_pruned::NewOrderSingle>(
            [](nf::SessionContext& ctx, const fix_pruned::NewOrderSingleView& req) noexcept {
                const auto cid = req.cl_ord_id();
                const std::string_view id = cid.ok() ? cid.value() : std::string_view{"ORD-1"};
                return ctx.send_stream<fix_pruned::ExecutionReport>([&](auto& w) noexcept {
                    w.order_id("ORDER-1").cl_ord_id(id).exec_id("EXEC-1")
                     .exec_type('0').ord_status('0').symbol("AAPL").side('1')
                     .order_qty(nf::Decimal{100, 0}).leaves_qty(nf::Decimal{100, 0})
                     .cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
                }).status();
            });

        std::thread srv_thr([&] { (void)engine.run(); });
        std::uint16_t bound_port = 0;
        for (int w = 0; w < 1000; ++w) {
            const auto ep = engine.listener_endpoint("main");
            if (ep.ok() && ep.value().port != 0) {
                bound_port = ep.value().port;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (bound_port == 0) {
            std::cerr << "5A listener_endpoint timeout\n";
            engine.request_stop();
            srv_thr.join();
            std::filesystem::remove_all(dir);
            return false;
        }

        struct ClientConn {
            int fd{-1};
            std::uint64_t seq{1};
            nf::detail::StaticSessionPrefix prefix{};
            std::vector<char> rx{};
            std::size_t head{0}, tail{0};
        };
        std::vector<ClientConn> conns(kSessions);
        nf::detail::FastUtcClock live_clk{};
        const std::string init_wt{live_clk.wall_time()};
        const std::string_view wt{init_wt};
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(bound_port);

        // Connect and logon all 200 concurrent FIX sessions before measurement!
        bool logon_ok = true;
        for (std::size_t s = 0; s < kSessions; ++s) {
            auto& c = conns[s];
            c.rx.resize(16384);
            const std::string comp = "BUY-" + std::to_string(s);
            (void)c.prefix.init(nf::FixVersion::fix44, comp, "SELL");
            c.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (c.fd < 0 || ::connect(c.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                logon_ok = false;
                break;
            }
            int one = 1;
            ::setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            std::array<char, 256> lbuf{};
            auto logon = nf::message<"A">().set<98>(0).set<108>(60);
            auto enc = nf::encode_fix(logon, nf::SessionHeader{comp, "SELL", c.seq++, wt}, lbuf);
            if (!enc.ok() || !send_all_blocking(c.fd, {lbuf.data(), enc.value()}) ||
                !recv_one_fix_frame(c.fd, c.rx, c.head, c.tail)) {
                logon_ok = false;
                break;
            }
            const int fl = ::fcntl(c.fd, F_GETFL, 0);
            ::fcntl(c.fd, F_SETFL, fl | O_NONBLOCK);
        }
        if (!logon_ok) {
            for (auto& c : conns) if (c.fd >= 0) ::close(c.fd);
            engine.request_stop();
            srv_thr.join();
            std::filesystem::remove_all(dir);
            return false;
        }

        std::vector<std::vector<std::uint64_t>> thread_lats(kClientThreads);
        for (auto& v : thread_lats) v.reserve((kSessions / kClientThreads + 1) * kOrdersPerSess);
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<bool> ok_all{true};
        std::vector<std::thread> workers;
        workers.reserve(kClientThreads);

        for (std::size_t ti = 0; ti < kClientThreads; ++ti) {
            workers.emplace_back([&, ti] {
                const std::size_t begin_s = (ti * kSessions) / kClientThreads;
                const std::size_t end_s = ((ti + 1) * kSessions) / kClientThreads;
                std::array<char, 512> obuf{};
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) {
#if defined(__x86_64__)
                    __builtin_ia32_pause();
#endif
                }
                for (std::size_t round = 0; round < kOrdersPerSess; ++round) {
                    for (std::size_t s = begin_s; s < end_s; ++s) {
                        auto& c = conns[s];
                        const auto enc = nf::encode_session_stream<fix_pruned::NewOrderSingle>(
                            obuf, c.prefix, c.seq++, wt, std::nullopt,
                            [&](auto& w) noexcept {
                                w.cl_ord_id("ORD-200S").symbol("AAPL").side('1').transact_time(wt)
                                 .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2});
                            });
                        const std::uint64_t t0 = now_ns();
                        if (!enc.ok() || !send_all_blocking(c.fd, {obuf.data(), enc.value()}) ||
                            !recv_one_fix_frame(c.fd, c.rx, c.head, c.tail)) {
                            ok_all.store(false, std::memory_order_relaxed);
                            return;
                        }
                        thread_lats[ti].push_back(now_ns() - t0);
                    }
                }
            });
        }

        while (ready.load(std::memory_order_acquire) < static_cast<int>(kClientThreads)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        nf::bench_audit::reset();
        nf::bench_audit::enable();
        const std::uint64_t tw0 = now_ns();
        go.store(true, std::memory_order_release);
        for (auto& w : workers) w.join();
        const std::uint64_t tw = now_ns() - tw0;
        nf::bench_audit::disable();
        const std::uint64_t allocs = nf::bench_audit::calls();

        for (auto& c : conns) if (c.fd >= 0) ::close(c.fd);
        engine.request_stop();
        srv_thr.join();
        std::filesystem::remove_all(dir);
        if (!ok_all.load()) return false;

        std::vector<std::uint64_t> merged;
        merged.reserve(kSessions * kOrdersPerSess);
        for (const auto& v : thread_lats) merged.insert(merged.end(), v.begin(), v.end());
        const auto d = summarize(merged, allocs);
        const double ord_s = (static_cast<double>(merged.size()) * 1e9) / static_cast<double>(tw);
        print_us("200 Active Sessions (Sharded 4c, 1 port)", d, ord_s, "ord/s");
    }

    // 5B: Multi-Shard Pipelined High-Load Throughput (>1,000,000 wire msgs/sec)
    {
        const unsigned hw = std::max(2U, std::thread::hardware_concurrency());
        const std::size_t kShards = std::min<std::size_t>(8U, std::max<std::size_t>(4U, hw / 2U));
        const std::size_t kSessions = kShards * 2U;
        constexpr std::size_t kBatch = 64;
        constexpr std::size_t kBatchesPerSess = 250; // 16,000 orders/session

        char pat[] = "/tmp/nimblefix-chron-1m-XXXXXX";
        char* raw_dir = ::mkdtemp(pat);
        if (!raw_dir) return false;
        std::string dir{raw_dir};

        const std::uint16_t port = pick_free_port();
        if (port == 0) { std::filesystem::remove_all(dir); return false; }

        nf::ShardedEngineConfig scfg{};
        scfg.shard_count = kShards;
        for (std::size_t i = 0; i < kShards; ++i) scfg.cpu_cores.push_back(static_cast<int>(i % hw));
        scfg.base.storage.directory = dir;
        scfg.base.storage.journal_capacity_bytes = 32U * 1024U * 1024U;
        scfg.base.storage.segment_bytes = 8U * 1024U * 1024U;
        scfg.base.storage.journal_max_records = 131'072;
        scfg.base.storage.async_maintenance = true;
        scfg.base.max_sessions = kSessions + 8;
        scfg.base.max_pending_connections = kSessions + 8;
        scfg.base.heartbeat_ms = 60'000;
        scfg.base.io_backend = nf::IoBackendConfig::busy_poll();

        auto created = nf::ShardedEngine<fix_pruned::Schema, nf::Inline>::create(scfg);
        if (!created.ok()) { std::filesystem::remove_all(dir); return false; }
        auto engine = std::move(created).value();
        if (!engine.add_listener({"main", {"127.0.0.1", 0}, 256}).ok()) {
            std::filesystem::remove_all(dir);
            return false;
        }
        for (std::size_t s = 0; s < kSessions; ++s) {
            nf::AcceptorConfig ac{};
            ac.name = "p-" + std::to_string(s);
            ac.listener = "main";
            ac.local_comp_id = "SELL";
            ac.remote_comp_id = "PBUY-" + std::to_string(s);
            ac.settings.verify_checksum = false;
            if (!engine.add_acceptor(ac).ok()) { std::filesystem::remove_all(dir); return false; }
        }
        (void)engine.ignore<fix_pruned::ExecutionReport>("outbound");
        (void)engine.ignore<fix_pruned::OrderCancelRequest>("unused");
        (void)engine.ignore<fix_pruned::OrderCancelReject>("unused");
        (void)engine.on<fix_pruned::NewOrderSingle>(
            [](nf::SessionContext& ctx, const fix_pruned::NewOrderSingleView& req) noexcept {
                const auto cid = req.cl_ord_id();
                const std::string_view id = cid.ok() ? cid.value() : std::string_view{"ORD-1"};
                return ctx.send_stream<fix_pruned::ExecutionReport>([&](auto& w) noexcept {
                    w.order_id("ORDER-1").cl_ord_id(id).exec_id("EXEC-1")
                     .exec_type('0').ord_status('0').symbol("AAPL").side('1')
                     .order_qty(nf::Decimal{100, 0}).leaves_qty(nf::Decimal{100, 0})
                     .cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
                }).status();
            });

        std::thread srv_thr([&] { (void)engine.run(); });
        std::uint16_t bound_port = 0;
        for (int w = 0; w < 1000; ++w) {
            const auto ep = engine.listener_endpoint("main");
            if (ep.ok() && ep.value().port != 0) {
                bound_port = ep.value().port;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (bound_port == 0) {
            engine.request_stop();
            srv_thr.join();
            std::filesystem::remove_all(dir);
            return false;
        }

        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<bool> ok_all{true};
        std::vector<std::vector<std::uint64_t>> batch_lats(kSessions);
        for (auto& v : batch_lats) v.reserve(kBatchesPerSess);

        std::vector<std::thread> clients;
        clients.reserve(kSessions);
        for (std::size_t s = 0; s < kSessions; ++s) {
            clients.emplace_back([&, s] {
                nf::detail::FastUtcClock live_clk{};
                const std::string init_wt{live_clk.wall_time()};
                const std::string_view wt{init_wt};
                const std::string comp = "PBUY-" + std::to_string(s);
                nf::detail::StaticSessionPrefix prefix{};
                (void)prefix.init(nf::FixVersion::fix44, comp, "SELL");

                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                addr.sin_port = htons(bound_port);
                int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
                if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                    if (fd >= 0) ::close(fd);
                    ok_all.store(false, std::memory_order_relaxed);
                    ready.fetch_add(1, std::memory_order_release);
                    return;
                }
                int one = 1;
                ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                std::vector<char> rx(131072);
                std::vector<char> tx(32768);
                std::size_t head = 0, tail = 0;
                std::uint64_t seq = 1;

                auto logon = nf::message<"A">().set<98>(0).set<108>(60);
                auto lenc = nf::encode_fix(logon, nf::SessionHeader{comp, "SELL", seq++, wt}, tx);
                if (!lenc.ok() || !send_all_blocking(fd, {tx.data(), lenc.value()}) ||
                    !recv_one_fix_frame(fd, rx, head, tail)) {
                    ::close(fd);
                    ok_all.store(false, std::memory_order_relaxed);
                    ready.fetch_add(1, std::memory_order_release);
                    return;
                }
                const int fl = ::fcntl(fd, F_GETFL, 0);
                ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);

                // Warmup 10 batches
                for (std::size_t b = 0; b < 10; ++b) {
                    std::size_t used = 0;
                    for (std::size_t k = 0; k < kBatch; ++k) {
                        const auto enc = nf::encode_session_stream<fix_pruned::NewOrderSingle>(
                            std::span<char>{tx.data() + used, tx.size() - used}, prefix, seq++, wt, std::nullopt,
                            [&](auto& w) noexcept {
                                w.cl_ord_id("ORD-PIPE").symbol("AAPL").side('1').transact_time(wt)
                                 .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2});
                            });
                        used += enc.value();
                    }
                    (void)send_all_blocking(fd, {tx.data(), used});
                    for (std::size_t k = 0; k < kBatch; ++k) (void)recv_one_fix_frame(fd, rx, head, tail);
                }

                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) {
#if defined(__x86_64__)
                    __builtin_ia32_pause();
#endif
                }

                for (std::size_t b = 0; b < kBatchesPerSess; ++b) {
                    std::size_t used = 0;
                    for (std::size_t k = 0; k < kBatch; ++k) {
                        const auto enc = nf::encode_session_stream<fix_pruned::NewOrderSingle>(
                            std::span<char>{tx.data() + used, tx.size() - used}, prefix, seq++, wt, std::nullopt,
                            [&](auto& w) noexcept {
                                w.cl_ord_id("ORD-PIPE").symbol("AAPL").side('1').transact_time(wt)
                                 .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2});
                            });
                        used += enc.value();
                    }
                    const std::uint64_t t0 = now_ns();
                    if (!send_all_blocking(fd, {tx.data(), used})) {
                        ok_all.store(false, std::memory_order_relaxed);
                        break;
                    }
                    for (std::size_t k = 0; k < kBatch; ++k) {
                        if (!recv_one_fix_frame(fd, rx, head, tail)) {
                            ok_all.store(false, std::memory_order_relaxed);
                            break;
                        }
                    }
                    batch_lats[s].push_back((now_ns() - t0) / kBatch);
                }
                ::close(fd);
            });
        }

        while (ready.load(std::memory_order_acquire) < static_cast<int>(kSessions)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        nf::bench_audit::reset();
        nf::bench_audit::enable();
        const std::uint64_t tw0 = now_ns();
        go.store(true, std::memory_order_release);
        for (auto& th : clients) th.join();
        const std::uint64_t tw = now_ns() - tw0;
        nf::bench_audit::disable();
        const std::uint64_t allocs = nf::bench_audit::calls();

        engine.request_stop();
        srv_thr.join();
        std::filesystem::remove_all(dir);
        if (!ok_all.load()) return false;

        std::vector<std::uint64_t> merged;
        for (const auto& v : batch_lats) merged.insert(merged.end(), v.begin(), v.end());
        const std::size_t total_orders = kSessions * kBatchesPerSess * kBatch;
        const std::size_t total_wire_msgs = total_orders * 2U; // NewOrderSingle + ExecutionReport
        const double wire_msgs_s = (static_cast<double>(total_wire_msgs) * 1e9) / static_cast<double>(tw);
        const double orders_s = (static_cast<double>(total_orders) * 1e9) / static_cast<double>(tw);
        const auto d = summarize(merged, allocs);
        print_us("Pipelined ShardedEngine (amortized/order)", d, wire_msgs_s, "msgs/s");
        std::cout << "  -> Sustained Gateway Throughput (" << kShards << " shards, " << kSessions
                  << " sessions): " << static_cast<std::uint64_t>(orders_s) << " orders/sec ("
                  << static_cast<std::uint64_t>(wire_msgs_s) << " wire FIX msgs/sec) | allocs=" << allocs << "\n";
    }
    return true;
}

// ---------------------------------------------------------------------------
// Suite 6: Multi-Segment Rotation & Retention Soak (Sync vs Async Maintenance)
// ---------------------------------------------------------------------------
bool run_suite6_segment_rotation_soak() {
    constexpr std::size_t soak_orders = 12'000;
    std::cout << "\n=== Suite 6: Multi-Segment Rotation & Retention Soak (" << soak_orders
              << " round-trips, 64 KiB segments -> ~95 live segment rotations) ===\n";

    auto run_soak = [&](bool async_maint, std::string_view label) -> bool {
        char pat[] = "/tmp/nimblefix-chron-soak-XXXXXX";
        char* raw_dir = ::mkdtemp(pat);
        if (!raw_dir) return false;
        std::string dir{raw_dir};

        nf::DirectInitiatorConfig cfg{};
        cfg.host = "in-memory";
        cfg.port = 0;
        cfg.storage_directory = dir;
        cfg.local_comp_id = "BUY";
        cfg.remote_comp_id = "SELL";
        cfg.journal_capacity_bytes = 2U * 1024U * 1024U;
        cfg.journal_segment_bytes = 64U * 1024U;
        cfg.journal_max_segments = 16;
        cfg.journal_max_records = 16'384;
        cfg.retain_outbound_messages = 128;
        cfg.journal_async_maintenance = async_maint;

        auto opened = nf::DirectInitiator<fix_pruned::Schema, CountHandler, InMemTransport>::open(std::move(cfg));
        if (!opened.ok()) { std::filesystem::remove_all(dir); return false; }
        auto init = std::move(opened).value();
        if (!init.connect().ok()) { std::filesystem::remove_all(dir); return false; }

        constexpr std::string_view wt{"20261130-09:30:01.000"};
        nf::detail::StaticSessionPrefix peer_prefix{};
        (void)peer_prefix.init(nf::FixVersion::fix44, "SELL", "BUY");
        std::array<char, 512> peer_buf{};
        std::uint64_t peer_seq = 1;
        {
            auto logon = nf::message<"A">().set<98>(0).set<108>(60);
            auto enc = nf::encode_fix(logon, nf::SessionHeader{"SELL", "BUY", peer_seq++, wt}, peer_buf);
            init.transport().feed_rx({peer_buf.data(), enc.value()});
            if (!init.poll_once(1, wt).ok() || !init.is_active()) {
                std::filesystem::remove_all(dir);
                return false;
            }
        }

        auto write_ord = [&](auto& w) noexcept {
            w.cl_ord_id("ORD-SOAK").symbol("AAPL").side('1').transact_time(wt)
             .order_qty(nf::Decimal{100, 0}).ord_type('2').price(nf::Decimal{18525, 2});
        };

        std::vector<std::uint64_t> lats;
        lats.reserve(soak_orders);
        std::uint64_t allocs = 0;

        for (std::size_t i = 0; i < soak_orders; ++i) {
            // Piggyback 369=LastMsgSeqNumProcessed every 128 orders (1 segment worth) so retention
            // prunes full retired segments cleanly without forcing a checkpoint rewrite every single order.
            const std::optional<std::uint64_t> acked_out = ((i & 127U) == 127U)
                ? std::optional<std::uint64_t>{i + 1U}
                : std::nullopt;
            const auto enc = nf::encode_session_stream<fix_pruned::ExecutionReport>(
                peer_buf, peer_prefix, peer_seq++, wt, acked_out,
                [](auto& w) noexcept {
                    w.order_id("ORDER-1").cl_ord_id("ORD-SOAK").exec_id("EXEC-1")
                     .exec_type('0').ord_status('0').symbol("AAPL").side('1')
                     .order_qty(nf::Decimal{100, 0}).leaves_qty(nf::Decimal{100, 0})
                     .cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
                });
            init.transport().feed_rx({peer_buf.data(), enc.value()});

            nf::bench_audit::reset();
            nf::bench_audit::enable();
            const std::uint64_t t0 = now_ns();
            const auto s1 = init.send_stream<fix_pruned::NewOrderSingle>(write_ord, 10 + i, wt);
            const auto s2 = init.poll_once(10 + i, wt);
            if (!async_maint && init.needs_maintenance()) {
                (void)init.poll_maintenance();
            }
            const std::uint64_t t1 = now_ns();
            nf::bench_audit::disable();
            allocs += nf::bench_audit::calls();
            if (!s1.ok() || !s2.ok()) {
                std::cerr << "soak failed at i=" << i << " s1=" << s1.status().message()
                          << " s2=" << s2.message() << "\n";
                std::filesystem::remove_all(dir);
                return false;
            }
            lats.push_back(t1 - t0);
        }
        (void)init.flush_maintenance();
        std::filesystem::remove_all(dir);

        const auto d = summarize(lats, allocs);
        const double sum_ns = static_cast<double>(std::accumulate(lats.begin(), lats.end(), std::uint64_t{0}));
        print_ns(label, d, (static_cast<double>(soak_orders) * 1e9) / std::max(1.0, sum_ns), "rt/s");
        std::cout << "    max=" << std::fixed << std::setprecision(1) << d.max_ns / 1000.0 << " us\n";
        return true;
    };

    if (!run_soak(false, "Sync poll_maintenance() on thread")) return false;
    if (!run_soak(true, "Async background Journal maintainer")) return false;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view suite = argc > 1 ? std::string_view{argv[1]} : std::string_view{"all"};
    const std::size_t samples = argc > 2 ? std::stoull(argv[2]) : 20'000;
    const std::size_t warmup = std::min<std::size_t>(3'000, std::max<std::size_t>(500, samples / 5));

    std::cout << "====================================================================================\n"
              << "NimbleFIX Chronicle-Grade High-Load, Ceiling, Warmup & Soak Benchmark Suite\n"
              << "====================================================================================\n";

    if (suite == "all" || suite == "ceiling") {
        if (!run_suite1_ceiling(warmup, samples)) return 1;
    }
    if (suite == "all" || suite == "raw-tcp") {
        if (!run_suite2_raw_tcp_subtraction(warmup, samples)) return 2;
    }
    if (suite == "all" || suite == "cold-cache") {
        if (!run_suite3_cold_cache_warmup()) return 3;
    }
    if (suite == "all" || suite == "paced-40k") {
        if (!run_suite4_paced_40k()) return 4;
    }
    if (suite == "all" || suite == "scale") {
        if (!run_suite5_high_concurrency_and_throughput()) return 5;
    }
    if (suite == "all" || suite == "soak") {
        if (!run_suite6_segment_rotation_soak()) return 6;
    }
    return 0;
}
