#include <nimblefix/connection_strategy.hpp>
#include <nimblefix/engine.hpp>
#include <nimblefix/fix44_sample.hpp>
#include <nimblefix/settings.hpp>
#include <nimblefix/sharded_engine.hpp>
#include <nimblefix/telemetry.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace nf = nimblefix;
namespace fix = nimblefix::fix44_sample;

namespace {

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::cerr << __FILE__ << ":" << __LINE__ << ": failed: " #cond "\n"; ++g_failures; } } while (0)

struct TempDir {
    std::string path;
    TempDir() {
        char pat[] = "/tmp/nimblefix-p4-XXXXXX";
        char* p = ::mkdtemp(pat);
        if (!p) std::abort();
        path = p;
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

std::chrono::system_clock::time_point utc_tp(int year, unsigned month, unsigned day,
                                             int hour, int minute, int second) {
    using namespace std::chrono;
    const year_month_day ymd{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
    return sys_days{ymd} + hours{hour} + minutes{minute} + seconds{second};
}

template <class EngineT>
std::uint16_t wait_listener_port(const EngineT& engine, std::string_view name) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto ep = engine.listener_endpoint(name);
        if (ep.ok() && ep.value().port != 0) return ep.value().port;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return 0;
}

template <class EngineT>
bool wait_state(const EngineT& engine, std::string_view name, nf::SessionState target,
                std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto s = engine.snapshot(name);
        if (s.ok() && s.value().state == target) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

int raw_tcp_connect(std::uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// ---------------------------------------------------------------------------
// 1. IANA Timezone + Automatic DST & Chained / Multi-Segment SessionSchedule
// ---------------------------------------------------------------------------
void test_timezone_and_chained_schedules() {
    // Invalid timezone names must fail validation.
    {
        nf::SessionSchedule bad{};
        bad.enabled = true;
        bad.timezone = "Mars/Olympus";
        CHECK(!bad.validate().ok());

        bad.timezone = "../etc/passwd";
        CHECK(!bad.validate().ok());
    }

    // US Equity hours: 09:30..16:00 Mon-Fri in America/New_York (automatic EST/EDT DST).
    {
        nf::SessionSchedule nyse{};
        nyse.enabled = true;
        nyse.timezone = "America/New_York";
        nyse.weekdays = (1U << 1) | (1U << 2) | (1U << 3) | (1U << 4) | (1U << 5); // Mon-Fri
        nyse.start_second_utc = 9U * 3600U + 30U * 60U;
        nyse.end_second_utc = 16U * 3600U;
        CHECK(nyse.validate().ok());

        // Winter (2026-01-15 Thu, EST = UTC-5): 09:30 EST = 14:30 UTC, 16:00 EST = 21:00 UTC.
        CHECK(!nyse.contains(utc_tp(2026, 1, 15, 14, 29, 59)));
        CHECK(nyse.contains(utc_tp(2026, 1, 15, 14, 30, 0)));
        CHECK(nyse.contains(utc_tp(2026, 1, 15, 20, 59, 59)));
        CHECK(!nyse.contains(utc_tp(2026, 1, 15, 21, 0, 0)));
        const auto win_w1 = nyse.window_id(utc_tp(2026, 1, 15, 14, 30, 0));
        const auto win_w2 = nyse.window_id(utc_tp(2026, 1, 15, 20, 0, 0));
        CHECK(win_w1 != 0 && win_w1 == win_w2);

        // Summer (2026-07-15 Wed, EDT = UTC-4): 09:30 EDT = 13:30 UTC, 16:00 EDT = 20:00 UTC.
        CHECK(!nyse.contains(utc_tp(2026, 7, 15, 13, 29, 59)));
        CHECK(nyse.contains(utc_tp(2026, 7, 15, 13, 30, 0)));
        CHECK(nyse.contains(utc_tp(2026, 7, 15, 19, 59, 59)));
        CHECK(!nyse.contains(utc_tp(2026, 7, 15, 20, 0, 0)));

        // Day after US spring-forward (2026-03-08 Sun -> Mon 2026-03-09 is EDT = UTC-4).
        CHECK(nyse.contains(utc_tp(2026, 3, 9, 13, 30, 0)));
        CHECK(!nyse.contains(utc_tp(2026, 3, 9, 20, 0, 0)));

        // Day after US fall-back (2026-11-01 Sun -> Mon 2026-11-02 is EST = UTC-5).
        CHECK(!nyse.contains(utc_tp(2026, 11, 2, 13, 30, 0)));
        CHECK(nyse.contains(utc_tp(2026, 11, 2, 14, 30, 0)));
    }

    // Intra-day chained segments (Shanghai morning 09:30-11:30 + afternoon 13:00-15:00 Asia/Shanghai).
    {
        constexpr std::uint8_t kMonFri = (1U << 1) | (1U << 2) | (1U << 3) | (1U << 4) | (1U << 5);
        nf::SessionSchedule sse{};
        sse.enabled = true;
        sse.timezone = "Asia/Shanghai"; // UTC+8, no DST
        sse.windows = {
            nf::ScheduleWindow::daily(kMonFri, 9U * 3600U + 30U * 60U, 11U * 3600U + 30U * 60U, /*group=*/1),
            nf::ScheduleWindow::daily(kMonFri, 13U * 3600U, 15U * 3600U, /*group=*/1),
        };
        CHECK(sse.validate().ok());

        // Mon 2026-01-12: 09:30 CST = 01:30 UTC; 12:00 CST = 04:00 UTC (lunch); 14:00 CST = 06:00 UTC.
        const auto mon_am = sse.window_id(utc_tp(2026, 1, 12, 1, 45, 0));
        const auto mon_lunch = sse.window_id(utc_tp(2026, 1, 12, 4, 0, 0));
        const auto mon_pm = sse.window_id(utc_tp(2026, 1, 12, 6, 0, 0));
        const auto tue_am = sse.window_id(utc_tp(2026, 1, 13, 1, 45, 0));
        CHECK(mon_am != 0);
        CHECK(mon_lunch == 0);
        CHECK(mon_pm == mon_am); // Chained: same logical trading day window_id across lunch break!
        CHECK(tue_am != 0 && tue_am != mon_am);

        // Unchained (chain_group = 0) produces distinct window_ids per segment.
        sse.windows[0].chain_group = 0;
        sse.windows[1].chain_group = 0;
        CHECK(sse.window_id(utc_tp(2026, 1, 12, 1, 45, 0)) !=
              sse.window_id(utc_tp(2026, 1, 12, 6, 0, 0)));
    }

    // Multi-day continuous weekly window (Sun 17:00 -> Fri 16:00 America/New_York).
    {
        nf::SessionSchedule weekly{};
        weekly.enabled = true;
        weekly.timezone = "America/New_York";
        weekly.windows = {
            nf::ScheduleWindow::weekly(/*Sun=*/0, 17U * 3600U, /*Fri=*/5, 16U * 3600U, /*group=*/0),
        };
        CHECK(weekly.validate().ok());

        // Sun 2026-01-11 16:59 EST = 21:59 UTC (outside); 17:00 EST = 22:00 UTC (inside).
        CHECK(!weekly.contains(utc_tp(2026, 1, 11, 21, 59, 0)));
        const auto sun_open = weekly.window_id(utc_tp(2026, 1, 11, 22, 0, 0));
        const auto wed_mid = weekly.window_id(utc_tp(2026, 1, 14, 15, 0, 0));
        const auto fri_close = weekly.window_id(utc_tp(2026, 1, 16, 20, 59, 0)); // 15:59 EST
        CHECK(sun_open != 0 && wed_mid == sun_open && fri_close == sun_open);
        CHECK(!weekly.contains(utc_tp(2026, 1, 16, 21, 0, 0))); // Fri 16:00 EST
    }

    // Chained weekly maintenance-separated segments share one weekly window_id.
    {
        nf::SessionSchedule chained_wk{};
        chained_wk.enabled = true;
        chained_wk.timezone = "UTC";
        chained_wk.windows = {
            nf::ScheduleWindow::weekly(0, 22U * 3600U, 1, 21U * 3600U, /*group=*/7),
            nf::ScheduleWindow::weekly(1, 22U * 3600U, 2, 21U * 3600U, /*group=*/7),
        };
        CHECK(chained_wk.validate().ok());
        const auto seg1 = chained_wk.window_id(utc_tp(2026, 1, 12, 10, 0, 0));
        const auto maint = chained_wk.window_id(utc_tp(2026, 1, 12, 21, 30, 0));
        const auto seg2 = chained_wk.window_id(utc_tp(2026, 1, 13, 10, 0, 0));
        CHECK(seg1 != 0 && maint == 0 && seg2 == seg1);
    }

    if (g_failures == 0) std::cout << "[PASS] IANA TZif timezone (EST/EDT DST) & chained/weekly schedules\n";
}

// ---------------------------------------------------------------------------
// 2. Raw-TCP Accept Filtering (IP/CIDR Allowlist, Rate Limits, Custom Hook, SO_REUSEPORT)
// ---------------------------------------------------------------------------
void test_accept_filtering_and_rate_limiting() {
    // Malformed CIDR rejected at add_listener().
    {
        TempDir dir;
        nf::EngineConfig cfg{};
        cfg.storage.directory = dir.path;
        auto eng = nf::Engine<fix::Schema, nf::Inline>::create(cfg).value();
        nf::ListenerConfig bad{};
        bad.name = "bad";
        bad.endpoint = {"127.0.0.1", 0};
        bad.accept_filter.ip_allowlist = {"10.0.0.1/33"};
        CHECK(eng.add_listener(bad).status().code == nf::ErrorCode::invalid_config);
        bad.accept_filter.ip_allowlist = {"not-an-ip"};
        CHECK(eng.add_listener(bad).status().code == nf::ErrorCode::invalid_config);
    }

    // Denying allowlist rejects 127.0.0.1 with ErrorCode::access_denied at raw accept() time.
    {
        TempDir dir;
        nf::EngineConfig cfg{};
        cfg.storage.directory = dir.path;
        auto eng = nf::Engine<fix::Schema, nf::Inline>::create(cfg).value();
        nf::ListenerConfig lcfg{};
        lcfg.name = "restricted";
        lcfg.endpoint = {"127.0.0.1", 0};
        lcfg.socket_options.reuse_port = true;
        lcfg.accept_filter.ip_allowlist = {"10.0.0.0/8", "192.168.1.0/24"};
        CHECK(eng.add_listener(lcfg).ok());

        std::atomic<int> denied_events{0};
        CHECK(eng.on_error([&](const nf::ErrorEvent& ev) {
            if (ev.status.code == nf::ErrorCode::access_denied) denied_events.fetch_add(1);
        }).ok());

        std::thread t([&] { (void)eng.run(); });
        const std::uint16_t port = wait_listener_port(eng, "restricted");
        CHECK(port != 0);
        int fd = raw_tcp_connect(port);
        CHECK(fd >= 0);
        if (fd >= 0) {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (denied_events.load() == 0 && std::chrono::steady_clock::now() < d) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            char buf[8];
            const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
            CHECK(r <= 0); // Server closed socket immediately without Logon/TLS!
            ::close(fd);
        }
        CHECK(denied_events.load() >= 1);
        eng.request_stop();
        t.join();
    }

    // Allowing CIDR + rate limiting (max 2 conn/s, burst 2 -> 3rd rapid connection gets rate_limited).
    {
        TempDir dir;
        nf::EngineConfig cfg{};
        cfg.storage.directory = dir.path;
        auto eng = nf::Engine<fix::Schema, nf::Inline>::create(cfg).value();
        std::atomic<int> custom_calls{0};
        nf::ListenerConfig lcfg{};
        lcfg.name = "rl";
        lcfg.endpoint = {"127.0.0.1", 0};
        lcfg.accept_filter.ip_allowlist = {"127.0.0.0/8"};
        lcfg.accept_filter.per_ip_max_connections_per_sec = 2;
        lcfg.accept_filter.per_ip_burst_size = 2;
        lcfg.accept_filter.custom_filter = [&](std::string_view ip, std::uint16_t) -> nf::Status {
            custom_calls.fetch_add(1);
            return ip == "127.0.0.1" ? nf::Status::success() : nf::Status{nf::ErrorCode::access_denied};
        };
        CHECK(eng.add_listener(lcfg).ok());

        std::atomic<int> rate_limited_events{0};
        CHECK(eng.on_error([&](const nf::ErrorEvent& ev) {
            if (ev.status.code == nf::ErrorCode::rate_limited) rate_limited_events.fetch_add(1);
        }).ok());

        std::thread t([&] { (void)eng.run(); });
        const std::uint16_t port = wait_listener_port(eng, "rl");
        CHECK(port != 0);

        std::vector<int> fds;
        for (int i = 0; i < 4; ++i) {
            int fd = raw_tcp_connect(port);
            if (fd >= 0) fds.push_back(fd);
        }
        const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (rate_limited_events.load() < 2 && std::chrono::steady_clock::now() < d) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(custom_calls.load() == 2); // Custom hook ran only for rate-limit-admitted connections!
        CHECK(rate_limited_events.load() >= 2);
        for (int fd : fds) ::close(fd);
        eng.request_stop();
        t.join();
    }

    if (g_failures == 0) std::cout << "[PASS] raw-TCP accept filtering (CIDR allowlist, rate limits, custom hook, SO_REUSEPORT)\n";
}

// ---------------------------------------------------------------------------
// 3. Dynamic Session Lifecycle (Add / Remove / Activate / Deactivate) on Engine
// ---------------------------------------------------------------------------
void test_dynamic_session_lifecycle_engine() {
    TempDir dir_acc, dir_ini;

    nf::EngineConfig acc_cfg{};
    acc_cfg.storage.directory = dir_acc.path;
    acc_cfg.reconnect_delay_ms = 20;
    auto acceptor = nf::Engine<fix::Schema, nf::Inline>::create(acc_cfg).value();
    CHECK(acceptor.add_listener({"main", {"127.0.0.1", 0}}).ok());

    std::atomic<int> acc_orders{0};
    CHECK(acceptor.on<fix::NewOrderSingle>([&](nf::SessionContext& ctx, const fix::NewOrderSingleView& req) {
        acc_orders.fetch_add(1, std::memory_order_relaxed);
        return ctx.send_stream<fix::ExecutionReport>([&](auto& w) {
            w.order_id("DYN-1").exec_id("EX-1").cl_ord_id(req.cl_ord_id().value())
             .exec_type('0').ord_status('0').symbol("AAPL").side('1')
             .leaves_qty(nf::Decimal{100, 0}).cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
        }).status();
    }).ok());

    nf::EngineConfig ini_cfg{};
    ini_cfg.storage.directory = dir_ini.path;
    ini_cfg.reconnect_delay_ms = 20;
    auto initiator = nf::Engine<fix::Schema, nf::Inline>::create(ini_cfg).value();
    std::atomic<int> ini_reports{0};
    CHECK(initiator.on<fix::ExecutionReport>([&](nf::SessionContext&, const fix::ExecutionReportView&) {
        ini_reports.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    }).ok());

    // Start BOTH engines with ZERO pre-configured sessions!
    std::thread acc_t([&] { (void)acceptor.run(); });
    std::thread ini_t([&] { (void)initiator.run(); });
    const std::uint16_t port = wait_listener_port(acceptor, "main");
    CHECK(port != 0);
    while (!acceptor.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (!initiator.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // Dynamically add acceptor & initiator while running!
    auto acc_h = acceptor.add_acceptor({"acc-dyn", "main", "SELL", "BUY-DYN"});
    CHECK(acc_h.ok());
    auto ini_h = initiator.add_initiator({"ini-dyn", "BUY-DYN", "SELL", {"127.0.0.1", port}});
    CHECK(ini_h.ok());
    CHECK(wait_state(initiator, "ini-dyn", nf::SessionState::active));
    CHECK(wait_state(acceptor, "acc-dyn", nf::SessionState::active));

    auto sender = ini_h.value().sender<fix::Schema>();
    CHECK(sender.send_stream<fix::NewOrderSingle>([](auto& w) {
        w.cl_ord_id("DYN-ORD-1").symbol("AAPL").side('1')
         .transact_time("20261202-14:00:00.000").order_qty(nf::Decimal{100, 0}).ord_type('1');
    }).ok());
    {
        const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (ini_reports.load() < 1 && std::chrono::steady_clock::now() < d)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(acc_orders.load() == 1 && ini_reports.load() == 1);

    // Deactivate initiator -> graceful Logout & stays paused (no auto-reconnect).
    CHECK(initiator.deactivate_session("ini-dyn", "ops maintenance").ok());
    CHECK(wait_state(initiator, "ini-dyn", nf::SessionState::disconnected));
    CHECK(initiator.snapshot("ini-dyn").value().deactivated);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK(initiator.snapshot("ini-dyn").value().state == nf::SessionState::disconnected);

    // Reactivate initiator -> reconnects automatically!
    CHECK(initiator.activate_session("ini-dyn").ok());
    CHECK(wait_state(initiator, "ini-dyn", nf::SessionState::active));
    CHECK(!initiator.snapshot("ini-dyn").value().deactivated);

    // Deactivate acceptor -> drops active peer & refuses reconnects until reactivated.
    CHECK(acceptor.deactivate_session("acc-dyn", "acceptor pause").ok());
    CHECK(wait_state(acceptor, "acc-dyn", nf::SessionState::disconnected));
    CHECK(acceptor.snapshot("acc-dyn").value().deactivated);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK(acceptor.snapshot("acc-dyn").value().state == nf::SessionState::disconnected);

    CHECK(acceptor.activate_session("acc-dyn").ok());
    CHECK(wait_state(initiator, "ini-dyn", nf::SessionState::active));
    CHECK(wait_state(acceptor, "acc-dyn", nf::SessionState::active));

    // Dynamically remove both sessions while engines continue running!
    CHECK(initiator.remove_session("ini-dyn").ok());
    CHECK(acceptor.remove_session("acc-dyn").ok());
    CHECK(initiator.snapshot("ini-dyn").status().code == nf::ErrorCode::invalid_value);
    CHECK(acceptor.snapshot("acc-dyn").status().code == nf::ErrorCode::invalid_value);
    // Removed session's old Sender rejects cleanly with engine_stopped.
    CHECK(sender.send_stream<fix::NewOrderSingle>([](auto& w) {
        w.cl_ord_id("AFTER-RM").symbol("AAPL").side('1')
         .transact_time("20261202-14:00:00.000").order_qty(nf::Decimal{10, 0}).ord_type('1');
    }).status().code == nf::ErrorCode::engine_stopped);

    // Re-add session with the same name without restarting!
    CHECK(acceptor.add_acceptor({"acc-dyn", "main", "SELL", "BUY-DYN"}).ok());
    auto ini_h2 = initiator.add_initiator({"ini-dyn", "BUY-DYN", "SELL", {"127.0.0.1", port}});
    CHECK(ini_h2.ok());
    CHECK(wait_state(initiator, "ini-dyn", nf::SessionState::active));
    CHECK(ini_h2.value().sender<fix::Schema>().send_stream<fix::NewOrderSingle>([](auto& w) {
        w.cl_ord_id("DYN-ORD-2").symbol("AAPL").side('1')
         .transact_time("20261202-14:00:00.000").order_qty(nf::Decimal{50, 0}).ord_type('1');
    }).ok());
    {
        const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (ini_reports.load() < 2 && std::chrono::steady_clock::now() < d)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(acc_orders.load() == 2 && ini_reports.load() == 2);

    initiator.request_stop();
    ini_t.join();
    acceptor.request_stop();
    acc_t.join();

    if (g_failures == 0) std::cout << "[PASS] dynamic Engine session lifecycle (runtime add/deactivate/activate/remove/re-add)\n";
}

// ---------------------------------------------------------------------------
// 4. ShardedEngine Handshake Isolation + Runtime Dynamic Sessions across Shards
// ---------------------------------------------------------------------------
void test_sharded_handshake_isolation_and_dynamic_sessions() {
    TempDir dir_acc, dir_ini;

    nf::ShardedEngineConfig acc_scfg{};
    acc_scfg.shard_count = 2;
    acc_scfg.isolate_handshakes = true;
    acc_scfg.base.storage.directory = dir_acc.path;
    acc_scfg.base.reconnect_delay_ms = 20;

    auto acc_res = nf::ShardedEngine<fix::Schema, nf::Inline>::create(acc_scfg);
    CHECK(acc_res.ok());
    auto acceptor = std::move(acc_res).value();
    CHECK(acceptor.has_isolated_handshake_shard());

    nf::ListenerConfig lcfg{};
    lcfg.name = "main";
    lcfg.endpoint = {"127.0.0.1", 0};
    lcfg.accept_filter.ip_allowlist = {"127.0.0.1/32"};
    CHECK(acceptor.add_listener(lcfg).ok());

    std::atomic<int> acc_orders{0};
    std::mutex tid_mu;
    std::set<std::thread::id> trading_tids;
    CHECK(acceptor.on<fix::NewOrderSingle>([&](nf::SessionContext& ctx, const fix::NewOrderSingleView& req) {
        {
            std::lock_guard lock(tid_mu);
            trading_tids.insert(std::this_thread::get_id());
        }
        acc_orders.fetch_add(1, std::memory_order_relaxed);
        return ctx.send_stream<fix::ExecutionReport>([&](auto& w) {
            w.order_id("SH-ISO").exec_id("EX-ISO").cl_ord_id(req.cl_ord_id().value())
             .exec_type('0').ord_status('0').symbol("AAPL").side('1')
             .leaves_qty(nf::Decimal{100, 0}).cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
        }).status();
    }).ok());

    nf::ShardedEngineConfig ini_scfg{};
    ini_scfg.shard_count = 2;
    ini_scfg.base.storage.directory = dir_ini.path;
    ini_scfg.base.reconnect_delay_ms = 20;
    auto initiator = nf::ShardedEngine<fix::Schema, nf::Inline>::create(ini_scfg).value();
    std::atomic<int> ini_reports{0};
    CHECK(initiator.on<fix::ExecutionReport>([&](nf::SessionContext&, const fix::ExecutionReportView&) {
        ini_reports.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    }).ok());

    std::thread acc_t([&] { (void)acceptor.run(); });
    std::thread ini_t([&] { (void)initiator.run(); });
    const std::uint16_t port = wait_listener_port(acceptor, "main");
    CHECK(port != 0);
    while (!acceptor.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (!initiator.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // Dynamically add 2 acceptors (Shard 0 & Shard 1) routed from isolated handshake shard!
    CHECK(acceptor.add_acceptor({"acc-0", "main", "SELL", "ISO-BUY-0"}, 0).ok());
    CHECK(acceptor.add_acceptor({"acc-1", "main", "SELL", "ISO-BUY-1"}, 1).ok());

    auto h0 = initiator.add_initiator({"ini-0", "ISO-BUY-0", "SELL", {"127.0.0.1", port}}, 0);
    auto h1 = initiator.add_initiator({"ini-1", "ISO-BUY-1", "SELL", {"127.0.0.1", port}}, 1);
    CHECK(h0.ok() && h1.ok());
    CHECK(wait_state(initiator, "ini-0", nf::SessionState::active));
    CHECK(wait_state(initiator, "ini-1", nf::SessionState::active));

    for (int s = 0; s < 2; ++s) {
        auto snd = (s == 0 ? h0 : h1).value().sender<fix::Schema>();
        for (int i = 0; i < 10; ++i) {
            const auto id = "ISO-" + std::to_string(s) + "-" + std::to_string(i);
            CHECK(snd.send_stream<fix::NewOrderSingle>([&](auto& w) {
                w.cl_ord_id(id).symbol("AAPL").side('1')
                 .transact_time("20261202-14:00:00.000").order_qty(nf::Decimal{10, 0}).ord_type('1');
            }).ok());
        }
    }
    {
        const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (ini_reports.load() < 20 && std::chrono::steady_clock::now() < d)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(acc_orders.load() == 20 && ini_reports.load() == 20);
    {
        std::lock_guard lock(tid_mu);
        CHECK(trading_tids.size() == 2); // Both trading shards processed their sessions independently!
    }

    // Runtime deactivate + activate + remove on ShardedEngine with isolated handshake shard.
    CHECK(initiator.deactivate_session("ini-1", "pause shard 1").ok());
    CHECK(wait_state(initiator, "ini-1", nf::SessionState::disconnected));
    CHECK(initiator.activate_session("ini-1").ok());
    CHECK(wait_state(initiator, "ini-1", nf::SessionState::active));

    CHECK(initiator.remove_session("ini-1").ok());
    CHECK(acceptor.remove_session("acc-1").ok());
    CHECK(acceptor.snapshot("acc-1").status().code == nf::ErrorCode::invalid_value);

    initiator.request_stop();
    ini_t.join();
    acceptor.request_stop();
    acc_t.join();

    if (g_failures == 0) std::cout << "[PASS] ShardedEngine handshake isolation + dynamic runtime sessions\n";
}

// ---------------------------------------------------------------------------
// 5. Regression tests for R1 (deferred Logon 369 + recovery), R6 (Queued per-session
//    verify_checksum & custom LENGTH/DATA), R7 (ShardedEngine concurrent add race),
//    and R8 (Queued remove_session during in-flight callback LSan zero-leak).
// ---------------------------------------------------------------------------
void test_review_r1_r6_r7_r8_regressions() {
    // R1: Offline high-seq Logon(369=0) + GapFill(369=2) + deferred Logon + journal reopen recovery!
    {
        TempDir dir;
        nf::SessionConfig cfg;
        cfg.role = nf::SessionRole::acceptor;
        cfg.name = "R1_SRV";
        cfg.storage_directory = dir.path;
        cfg.session_key = nf::make_session_key(nf::FixVersion::fix44, "R1_SRV", "R1_CLI");
        cfg.local_comp_id = "R1_SRV";
        cfg.remote_comp_id = "R1_CLI";
        cfg.settings.emplace();
        cfg.settings->check_sending_time = false;

        auto make_wire = [](const std::string& body) {
            std::string res = "8=FIX.4.4\0019=" + std::to_string(body.size()) + "\001" + body;
            unsigned sum = 0;
            for (unsigned char c : res) sum += c;
            sum &= 255;
            res += "10=";
            res.push_back(static_cast<char>('0' + sum / 100));
            res.push_back(static_cast<char>('0' + sum / 10 % 10));
            res.push_back(static_cast<char>('0' + sum % 10));
            res.push_back('\001');
            return res;
        };

        {
            auto drv = nf::SessionDriver::create(cfg).value();
            constexpr std::string_view t0 = "20261203-00:00:00.000";
            CHECK(drv.connected(1000, t0).ok());
            const auto logon = make_wire(
                "35=A\00149=R1_CLI\00156=R1_SRV\00134=3\00152=20261203-00:00:00.000\001369=0\00198=0\001108=30\001");
            CHECK(drv.receive(logon, 1001, t0).ok());
            const auto sink = +[](void*, std::span<const char> bytes) noexcept -> nf::WriteResult {
                return {bytes.size(), false, nf::Status::success()};
            };
            CHECK(drv.flush(sink, nullptr, 1002, 65536).ok());
            const auto gf = make_wire(
                "35=4\00149=R1_CLI\00156=R1_SRV\00134=1\00152=20261203-00:00:00.000\00143=Y\001"
                "122=20261203-00:00:00.000\001369=2\001123=Y\00136=3\001");
            const auto g = drv.receive(gf, 1003, t0);
            CHECK(g.ok());
            CHECK(drv.state() == nf::SessionState::active);
        }
        // Reopen journal on restart to prove persisted deferred Logon passes monotonic 369 recovery scan!
        auto reopened = nf::SessionDriver::create(cfg);
        CHECK(reopened.ok());
        CHECK(reopened.value().next_inbound_seq() == 4);
    }

    // R6: Queued worker inherits per-session verify_checksum=false and custom LENGTH/DATA pairs!
    {
        TempDir dir_srv;
        static constexpr nf::LengthDataPair kCustomPairs[]{{9050, 9051}};
        nf::EngineConfig scfg{};
        scfg.storage.directory = dir_srv.path;
        auto server = nf::Engine<nf::FlatSchema, nf::Queued>::create(scfg).value();

        std::atomic<int> received{0};
        std::string captured_raw_data;
        std::mutex cap_mu;
        CHECK(server.on_message([&](nf::SessionContext&, const nf::FlatMessageView& msg) {
            if (const auto f = msg.find_unique(9051); f.ok()) {
                std::lock_guard lock(cap_mu);
                captured_raw_data.assign(f.value().value);
            }
            received.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());
        CHECK(server.add_listener({"L", {"127.0.0.1", 0}}).ok());
        nf::AcceptorConfig acfg{};
        acfg.name = "Q_CUSTOM";
        acfg.listener = "L";
        acfg.local_comp_id = "QSRV";
        acfg.remote_comp_id = "QCLI";
        acfg.settings.verify_checksum = false;
        acfg.settings.check_sending_time = false;
        acfg.settings.schema_wire_hints = nf::WireHints{kCustomPairs};
        CHECK(server.add_acceptor(acfg).ok());

        std::thread st([&] { (void)server.run(); });
        const std::uint16_t port = wait_listener_port(server, "L");
        CHECK(port != 0);

        auto make_raw = [](const std::string& body, bool corrupt_cs) {
            std::string res = "8=FIX.4.4\0019=" + std::to_string(body.size()) + "\001" + body;
            unsigned sum = 0;
            for (unsigned char c : res) sum += c;
            if (corrupt_cs) sum = (sum + 1) & 255;
            else sum &= 255;
            res += "10=";
            res.push_back(static_cast<char>('0' + sum / 100));
            res.push_back(static_cast<char>('0' + sum / 10 % 10));
            res.push_back(static_cast<char>('0' + sum % 10));
            res.push_back('\001');
            return res;
        };

        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(fd >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        const auto logon = make_raw("35=A\00149=QCLI\00156=QSRV\00134=1\00152=20261203-00:00:00.000\00198=0\001108=30\001", true);
        const auto order = make_raw("35=D\00149=QCLI\00156=QSRV\00134=2\00152=20261203-00:00:00.000\00111=O1\0019050=5\0019051=ab\001cd\001", true);
        CHECK(::send(fd, logon.data(), logon.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(logon.size()));
        CHECK(wait_state(server, "Q_CUSTOM", nf::SessionState::active));
        CHECK(::send(fd, order.data(), order.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(order.size()));
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (received.load() < 1 && std::chrono::steady_clock::now() < d)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(received.load() == 1);
        {
            std::lock_guard lock(cap_mu);
            CHECK(captured_raw_data == std::string_view("ab\001cd", 5));
        }
        ::close(fd);
        server.request_stop();
        st.join();
    }

    // R7: Concurrent ShardedEngine add_initiator with same name must allow at most 1 success!
    {
        TempDir dir;
        nf::ShardedEngineConfig scfg{};
        scfg.shard_count = 2;
        scfg.base.storage.directory = dir.path;
        scfg.base.max_sessions = 64;
        auto sharded = nf::ShardedEngine<nf::FlatSchema, nf::Inline>::create(scfg).value();
        CHECK(sharded.on_message([](nf::SessionContext&, const nf::FlatMessageView&) {
            return nf::Status::success();
        }).ok());
        std::thread owner([&] { (void)sharded.run(); });
        while (!sharded.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        for (int i = 0; i < 16; ++i) {
            const std::string name = "race-" + std::to_string(i);
            std::atomic<int> ready{0};
            std::atomic<bool> go{false};
            std::atomic<int> ok_count{0};
            auto fn = [&](std::size_t shard) {
                nf::InitiatorConfig ic{};
                ic.name = name;
                ic.sender_comp_id = "L" + std::to_string(shard) + "_" + std::to_string(i);
                ic.target_comp_id = "R";
                ic.endpoint = {"127.0.0.1", 1};
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) {}
                if (sharded.add_initiator(std::move(ic), shard).ok()) {
                    ok_count.fetch_add(1, std::memory_order_relaxed);
                }
            };
            std::thread t0(fn, 0), t1(fn, 1);
            while (ready.load(std::memory_order_acquire) < 2) {}
            go.store(true, std::memory_order_release);
            t0.join();
            t1.join();
            CHECK(ok_count.load() == 1);
        }
        sharded.request_stop();
        owner.join();
    }

    // R8: remove_session during in-flight Queued callback must NOT leak SessionControl/Sender!
    {
        TempDir dir_srv, dir_cli;
        std::atomic<bool> entered{false}, release{false}, completed{false};
        nf::EngineConfig sc{}, cc{};
        sc.storage.directory = dir_srv.path;
        cc.storage.directory = dir_cli.path;
        auto server = nf::Engine<nf::FlatSchema, nf::Queued>::create(sc).value();
        auto client = nf::Engine<nf::FlatSchema, nf::Inline>::create(cc).value();
        CHECK(server.on_message([](nf::SessionContext&, const nf::FlatMessageView&) {
            return nf::Status::success();
        }).ok());
        CHECK(client.on_message([](nf::SessionContext&, const nf::FlatMessageView&) {
            return nf::Status::success();
        }).ok());
        CHECK(server.on_session_active([&](nf::SessionContext&) {
            entered.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            completed.store(true, std::memory_order_release);
            return nf::Status::success();
        }).ok());
        CHECK(server.add_listener({"L", {"127.0.0.1", 0}}).ok());
        CHECK(server.add_acceptor({"S", "L", "SERVER", "CLIENT"}).ok());
        std::thread st([&] { (void)server.run(); });
        const std::uint16_t port = wait_listener_port(server, "L");
        CHECK(port != 0);
        CHECK(client.add_initiator({"C", "CLIENT", "SERVER", {"127.0.0.1", port}}).ok());
        std::thread ct([&] { (void)client.run(); });
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < d)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(entered.load());
        CHECK(server.remove_session("S").ok());
        release.store(true, std::memory_order_release);
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!completed.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < d)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(completed.load());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        server.request_stop();
        client.request_stop();
        st.join();
        ct.join();
    }

    if (g_failures == 0) std::cout << "[PASS] review regressions R1 (369), R6 (Queued hints/checksum), R7 (Sharded race), R8 (Queued remove leak)\n";
}

// ---------------------------------------------------------------------------
// 6. Second-pass review regressions (2026-12-03):
//    - R1: Inline callback reentrancy (remove_session in on_session_active & on_message,
//          add_acceptor rejection in callback, other sessions keep working, zero UAF)
//    - R2: Cross-midnight & cross-week chained SessionSchedule windows
//    - R3: Telemetry slot recycling across >64 dynamic session replacements + late-write safety
//    - R4: FailoverController uncapped exponential backoff (max_backoff_ms=0) & overflow saturation
// ---------------------------------------------------------------------------
void test_second_review_regressions() {
    // R1: Inline on_session_active & on_message self-removal without UAF while peer session keeps running.
    {
        TempDir dir_srv, dir_cli;
        nf::EngineConfig scfg{}, ccfg{};
        scfg.storage.directory = dir_srv.path;
        ccfg.storage.directory = dir_cli.path;
        auto server = nf::Engine<fix::Schema, nf::Inline>::create(scfg).value();
        auto client = nf::Engine<fix::Schema, nf::Inline>::create(ccfg).value();

        std::atomic<int> s1_active_removed{0};
        std::atomic<int> s2_orders{0};
        std::atomic<int> s3_msg_removed{0};
        std::atomic<int> reentrant_add_rejected{0};
        std::atomic<int> cli_reports{0};

        CHECK(server.on_session_active([&](nf::SessionContext& ctx) {
            if (ctx.session_name() == "s1_act") {
                // Structural addition inside an Inline callback must be rejected cleanly.
                const auto add_res = server.add_acceptor({"bad_reentrant", "L", "GW", "X"});
                if (!add_res.ok() && add_res.status().code == nf::ErrorCode::not_ready) {
                    reentrant_add_rejected.fetch_add(1, std::memory_order_relaxed);
                }
                const auto st = server.remove_session("s1_act");
                if (st.ok()) s1_active_removed.fetch_add(1, std::memory_order_relaxed);
                return st;
            }
            return nf::Status::success();
        }).ok());

        CHECK(server.on<fix::NewOrderSingle>([&](nf::SessionContext& ctx, const fix::NewOrderSingleView& req) {
            if (ctx.session_name() == "s3_msg") {
                const auto st = server.remove_session("s3_msg");
                if (st.ok()) s3_msg_removed.fetch_add(1, std::memory_order_relaxed);
                return st;
            }
            s2_orders.fetch_add(1, std::memory_order_relaxed);
            return ctx.send_stream<fix::ExecutionReport>([&](auto& w) {
                w.order_id("KEEP-1").exec_id("EX-K1").cl_ord_id(req.cl_ord_id().value())
                 .exec_type('0').ord_status('0').symbol("MSFT").side('1')
                 .leaves_qty(nf::Decimal{10, 0}).cum_qty(nf::Decimal{0, 0}).avg_px(nf::Decimal{0, 0});
            }).status();
        }).ok());

        CHECK(client.on<fix::ExecutionReport>([&](nf::SessionContext&, const fix::ExecutionReportView&) {
            cli_reports.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());

        CHECK(server.add_listener({"L", {"127.0.0.1", 0}}).ok());
        CHECK(server.add_acceptor({"s1_act", "L", "GW", "C1"}).ok());
        CHECK(server.add_acceptor({"s2_keep", "L", "GW", "C2"}).ok());
        CHECK(server.add_acceptor({"s3_msg", "L", "GW", "C3"}).ok());

        std::thread st([&] { (void)server.run(); });
        const std::uint16_t port = wait_listener_port(server, "L");
        CHECK(port != 0);
        while (!server.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));

        CHECK(client.add_initiator({"c1", "C1", "GW", {"127.0.0.1", port}}).ok());
        auto c2_h = client.add_initiator({"c2", "C2", "GW", {"127.0.0.1", port}});
        auto c3_h = client.add_initiator({"c3", "C3", "GW", {"127.0.0.1", port}});
        CHECK(c2_h.ok() && c3_h.ok());

        std::thread ct([&] { (void)client.run(); });
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (s1_active_removed.load() < 1 && std::chrono::steady_clock::now() < d)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(s1_active_removed.load() == 1);
        CHECK(reentrant_add_rejected.load() == 1);
        CHECK(server.snapshot("s1_act").status().code == nf::ErrorCode::invalid_value);

        // s3_msg removes itself inside on<NewOrderSingle> callback.
        CHECK(wait_state(client, "c3", nf::SessionState::active));
        CHECK(c3_h.value().sender<fix::Schema>().send_stream<fix::NewOrderSingle>([](auto& w) {
            w.cl_ord_id("RM-MSG-1").symbol("AAPL").side('1')
             .transact_time("20261203-14:00:00.000").order_qty(nf::Decimal{5, 0}).ord_type('1');
        }).ok());
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (s3_msg_removed.load() < 1 && std::chrono::steady_clock::now() < d)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(s3_msg_removed.load() == 1);
        CHECK(server.snapshot("s3_msg").status().code == nf::ErrorCode::invalid_value);

        // s2_keep continues processing orders cleanly after both self-removals!
        CHECK(wait_state(client, "c2", nf::SessionState::active));
        CHECK(c2_h.value().sender<fix::Schema>().send_stream<fix::NewOrderSingle>([](auto& w) {
            w.cl_ord_id("KEEP-ORD-1").symbol("MSFT").side('1')
             .transact_time("20261203-14:00:00.000").order_qty(nf::Decimal{10, 0}).ord_type('1');
        }).ok());
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (cli_reports.load() < 1 && std::chrono::steady_clock::now() < d)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(s2_orders.load() == 1 && cli_reports.load() == 1);

        client.request_stop();
        server.request_stop();
        ct.join();
        st.join();
    }

    // R2: Cross-midnight contiguous & gapped chained daily windows, plus cross-week Sat->Sun chained weekly windows.
    {
        nf::SessionSchedule cont{};
        cont.enabled = true;
        cont.timezone = "UTC";
        cont.windows = {
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 22U * 3600U, 24U * 3600U, 1),
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 0U, 2U * 3600U, 1),
        };
        CHECK(cont.validate().ok());
        const auto d3_23 = cont.window_id(utc_tp(2026, 12, 3, 23, 0, 0));
        const auto d4_01 = cont.window_id(utc_tp(2026, 12, 4, 1, 0, 0));
        const auto d4_12 = cont.window_id(utc_tp(2026, 12, 4, 12, 0, 0));
        const auto d4_23 = cont.window_id(utc_tp(2026, 12, 4, 23, 0, 0));
        CHECK(d3_23 != 0 && d3_23 == d4_01);
        CHECK(d4_12 == 0);
        CHECK(d4_23 != 0 && d4_23 != d3_23);

        // Cross-midnight with 1-hour midnight maintenance break.
        nf::SessionSchedule gapped{};
        gapped.enabled = true;
        gapped.timezone = "UTC";
        gapped.windows = {
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 22U * 3600U, 23U * 3600U + 30U * 60U, 1),
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 30U * 60U, 2U * 3600U, 1),
        };
        CHECK(gapped.validate().ok());
        const auto g3_23 = gapped.window_id(utc_tp(2026, 12, 3, 23, 0, 0));
        const auto g4_00 = gapped.window_id(utc_tp(2026, 12, 4, 0, 0, 0));
        const auto g4_01 = gapped.window_id(utc_tp(2026, 12, 4, 1, 0, 0));
        const auto g4_23 = gapped.window_id(utc_tp(2026, 12, 4, 23, 0, 0));
        CHECK(g3_23 != 0 && g4_00 == 0 && g4_01 == g3_23 && g4_23 != g3_23);

        // Cross-week Sat -> Sun chained weekly (2026-12-05 is Saturday, 2026-12-06 is Sunday).
        nf::SessionSchedule xwk{};
        xwk.enabled = true;
        xwk.timezone = "UTC";
        xwk.windows = {
            nf::ScheduleWindow::weekly(6, 22U * 3600U, 0, 21U * 3600U, 7),
            nf::ScheduleWindow::weekly(0, 22U * 3600U, 1, 21U * 3600U, 7),
        };
        CHECK(xwk.validate().ok());
        const auto sat_23 = xwk.window_id(utc_tp(2026, 12, 5, 23, 0, 0));
        const auto sun_10 = xwk.window_id(utc_tp(2026, 12, 6, 10, 0, 0));
        const auto sun_2130 = xwk.window_id(utc_tp(2026, 12, 6, 21, 30, 0));
        const auto mon_10 = xwk.window_id(utc_tp(2026, 12, 7, 10, 0, 0));
        const auto next_sat_23 = xwk.window_id(utc_tp(2026, 12, 12, 23, 0, 0));
        CHECK(sat_23 != 0 && sun_10 == sat_23 && sun_2130 == 0 && mon_10 == sat_23);
        CHECK(next_sat_23 != 0 && next_sat_23 != sat_23);
    }

    // R3: Telemetry slots are recycled safely across >64 dynamic session replacements (max_sessions=1).
    {
        TempDir dir;
        const auto tel_path = std::filesystem::path(dir.path) / "dyn.nfxt";
        nf::EngineConfig cfg{};
        cfg.storage.directory = dir.path;
        cfg.max_sessions = 1;
        cfg.telemetry_path = tel_path;
        auto eng = nf::Engine<fix::Schema, nf::Inline>::create(cfg).value();
        CHECK(eng.add_listener({"L", {"127.0.0.1", 0}}).ok());
        CHECK(eng.add_acceptor({"old", "L", "GW", "C0"}).ok());

        std::thread t([&] { (void)eng.run(); });
        CHECK(wait_listener_port(eng, "L") != 0);
        while (!eng.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));

        std::string cur = "old";
        for (int i = 1; i <= 80; ++i) {
            CHECK(eng.remove_session(cur).ok());
            cur = "dyn-" + std::to_string(i);
            CHECK(eng.add_acceptor({cur, "L", "GW", "C" + std::to_string(i)}).ok());
        }

        auto reader = nf::TelemetryReader::open(tel_path);
        CHECK(reader.ok());
        const auto snaps = reader.value().read_all();
        CHECK(snaps.size() == 1);
        CHECK(snaps.size() == 1 && snaps[0].name == "dyn-80");

        eng.request_stop();
        t.join();
    }

    // R3 (Queued late-write safety): retired session's in-flight worker callback does not corrupt a new session's telemetry slot,
    // and its slot is returned to the free pool once the callback finishes.
    {
        TempDir dir;
        const auto tel_path = std::filesystem::path(dir.path) / "queued_dyn.nfxt";
        nf::EngineConfig srv_cfg{};
        srv_cfg.storage.directory = dir.path;
        srv_cfg.max_sessions = 2;
        srv_cfg.telemetry_path = tel_path;
        auto srv = nf::Engine<fix::Schema, nf::Queued>::create(srv_cfg).value();
        CHECK(srv.add_listener({"L", {"127.0.0.1", 0}}).ok());
        CHECK(srv.add_acceptor({"old", "L", "GW", "C0"}).ok());

        std::promise<void> in_cb;
        std::promise<void> release_cb;
        auto release_fut = release_cb.get_future().share();
        std::atomic<bool> signaled{false};
        CHECK(srv.on_session_active([&](nf::SessionContext& s) -> nf::Status {
            if (s.session_name() == "old" && !signaled.exchange(true)) {
                in_cb.set_value();
                release_fut.wait();
            }
            return nf::Status::success();
        }).ok());

        std::thread srv_t([&] { (void)srv.run(); });
        const auto port = wait_listener_port(srv, "L");
        CHECK(port != 0);

        TempDir cdir;
        nf::EngineConfig cli_cfg{};
        cli_cfg.storage.directory = cdir.path;
        auto cli = nf::Engine<fix::Schema, nf::Inline>::create(cli_cfg).value();
        CHECK(cli.add_initiator({"c0", "C0", "GW", {"127.0.0.1", port}}).ok());
        std::thread cli_t([&] { (void)cli.run(); });

        CHECK(in_cb.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);

        // Remove "old" while its Queued callback still holds SessionControl; "old" must vanish from telemetry immediately.
        CHECK(srv.remove_session("old").ok());
        CHECK(srv.add_acceptor({"fresh", "L", "GW", "C1"}).ok());
        auto reader = nf::TelemetryReader::open(tel_path);
        CHECK(reader.ok());
        {
            const auto snaps = reader.value().read_all();
            CHECK(snaps.size() == 1);
            CHECK(snaps.size() == 1 && snaps[0].name == "fresh");
        }

        // Release "old"'s in-flight callback so its SessionControl destructs and returns slot 0 to the free list.
        release_cb.set_value();
        bool reused_ok = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            CHECK(srv.add_acceptor({"reused", "L", "GW", "C2"}).ok());
            const auto snaps = reader.value().read_all();
            if (snaps.size() == 2) {
                reused_ok = true;
                break;
            }
            CHECK(srv.remove_session("reused").ok());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(reused_ok);
        {
            const auto snaps = reader.value().read_all();
            CHECK(snaps.size() == 2);
            bool saw_fresh = false, saw_reused = false;
            for (const auto& s : snaps) {
                if (s.name == "fresh") {
                    saw_fresh = true;
                    CHECK(s.inbound_frames == 0 && s.outbound_frames == 0);
                } else if (s.name == "reused") {
                    saw_reused = true;
                }
            }
            CHECK(saw_fresh && saw_reused);
        }

        cli.request_stop();
        srv.request_stop();
        cli_t.join();
        srv_t.join();
    }

    // R4: FailoverController uncapped exponential backoff (max_backoff_ms=0), capped, constant, round-robin, & saturation.
    {
        nf::detail::FailoverController uncapped;
        nf::ConnectionStrategy st{};
        st.initial_backoff_ms = 100;
        st.max_backoff_ms = 0;
        st.backoff_multiplier = 2;
        uncapped.configure({{"127.0.0.1", 9000}}, st, 250);
        CHECK(uncapped.on_failure_or_disconnect(1000, false) == 100);
        CHECK(uncapped.on_failure_or_disconnect(1100, false) == 200);
        CHECK(uncapped.on_failure_or_disconnect(1300, false) == 400);
        CHECK(uncapped.on_failure_or_disconnect(1700, false) == 800);

        nf::detail::FailoverController capped;
        st.max_backoff_ms = 350;
        capped.configure({{"127.0.0.1", 9000}}, st, 250);
        CHECK(capped.on_failure_or_disconnect(1000, false) == 100);
        CHECK(capped.on_failure_or_disconnect(1100, false) == 200);
        CHECK(capped.on_failure_or_disconnect(1300, false) == 350);
        CHECK(capped.on_failure_or_disconnect(1650, false) == 350);

        nf::detail::FailoverController constant;
        st.max_backoff_ms = 0;
        st.backoff_multiplier = 1;
        constant.configure({{"127.0.0.1", 9000}}, st, 250);
        CHECK(constant.on_failure_or_disconnect(1000, false) == 100);
        CHECK(constant.on_failure_or_disconnect(1100, false) == 100);

        // Multi-endpoint round-robin with immediate failover and uncapped exponential backoff across cycles.
        nf::detail::FailoverController rr;
        st = nf::ConnectionStrategy::round_robin(100, 0, 2, 0, true);
        rr.configure({{"127.0.0.1", 9001}, {"127.0.0.1", 9002}}, st, 250);
        CHECK(rr.current_endpoint().port == 9001);
        CHECK(rr.on_failure_or_disconnect(1000, false) == 0);
        CHECK(rr.current_endpoint().port == 9002);
        CHECK(rr.on_failure_or_disconnect(1000, false) == 100);
        CHECK(rr.current_endpoint().port == 9001);
        CHECK(rr.on_failure_or_disconnect(1100, false) == 0);
        CHECK(rr.current_endpoint().port == 9002);
        CHECK(rr.on_failure_or_disconnect(1100, false) == 200);
        CHECK(rr.current_endpoint().port == 9001);
        CHECK(rr.on_failure_or_disconnect(1300, false) == 0);
        CHECK(rr.current_endpoint().port == 9002);
        CHECK(rr.on_failure_or_disconnect(1300, false) == 400);

        // Overflow saturation near uint32_t::max().
        nf::detail::FailoverController sat;
        st = nf::ConnectionStrategy{};
        st.initial_backoff_ms = 1'000'000'000U;
        st.max_backoff_ms = 0;
        st.backoff_multiplier = 10;
        sat.configure({{"127.0.0.1", 9000}}, st, 250);
        CHECK(sat.on_failure_or_disconnect(1000, false) == 1'000'000'000U);
        CHECK(sat.on_failure_or_disconnect(2000, false) == std::numeric_limits<std::uint32_t>::max());
    }

    if (g_failures == 0) std::cout << "[PASS] second review regressions R1 (Inline self-remove), R2 (cross-midnight/week chain), R3 (telemetry slot recycle), R4 (uncapped backoff)\n";
}

// =============================================================================
// 7. Follow-up review regressions (2026-12-03, efdaa4a):
//    - F2: ShardedEngine concurrent Inline callback remove_session (2 shards,
//          handshake isolation shard, and concurrent external management thread)
//    - F3: TelemetryWriter/TelemetryReader seqlock concurrent slot reuse consistency
//    - F4: Same-day & same-week long-gap chained windows + reversed contiguous midnight
//    - F5: TelemetryWriter move constructor & move assignment preserve/reset free_slots_
// =============================================================================
void test_followup_review_regressions() {
    // F2: Concurrent Inline callback remove_session across shards (both normal & handshake-isolated)
    //     + concurrent external management thread add/remove.
    for (const bool isolate_hs : {false, true}) {
        TempDir dir;
        nf::ShardedEngineConfig scfg{};
        scfg.shard_count = 2;
        scfg.isolate_handshakes = isolate_hs;
        scfg.base.storage.directory = std::filesystem::path(dir.path) / "srv";
        scfg.base.max_frame_bytes = 2048;
        scfg.base.logout_timeout_ms = 100;
        auto server = nf::ShardedEngine<nf::FlatSchema, nf::Inline>::create(scfg).value();

        std::atomic<bool> ready0{false}, ready1{false};
        std::atomic<int> returned{0};
        std::atomic<bool> inline_add_rejected{false};

        CHECK(server.on_message([](auto&, const auto&) { return nf::Status::success(); }).ok());
        CHECK(server.on_session_active([&](nf::SessionContext& ctx) {
            const std::string name{ctx.session_name()};
            if (name == "s1") {
                ready1.store(true, std::memory_order_release);
                const auto wait_end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while (!ready0.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < wait_end) {
                    std::this_thread::yield();
                }
                const auto add_st = server.add_acceptor({"bad_inline", "L", "GW", "CBAD"}, 1);
                if (!add_st.ok() && add_st.status().code == nf::ErrorCode::not_ready) {
                    inline_add_rejected.store(true, std::memory_order_release);
                }
            } else if (name == "s0") {
                ready0.store(true, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            } else {
                return nf::Status::success();
            }
            const auto st = server.remove_session(name);
            CHECK(st.ok());
            returned.fetch_add(1, std::memory_order_release);
            return st;
        }).ok());

        CHECK(server.add_listener({"L", {"127.0.0.1", 0}}).ok());
        CHECK(server.add_acceptor({"s0", "L", "GW", "C0"}, 0).ok());
        CHECK(server.add_acceptor({"s1", "L", "GW", "C1"}, 1).ok());

        std::thread srv_t([&] { CHECK(server.run().ok()); });
        std::uint16_t port = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto ep = server.listener_endpoint("L");
            if (ep.ok() && ep.value().port != 0 && server.running()) {
                port = ep.value().port;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(port != 0);

        // External management thread concurrently adds/removes unrelated sessions on both shards.
        std::atomic<bool> mgmt_done{false};
        std::thread mgmt_t([&] {
            for (int i = 0; i < 6; ++i) {
                const std::string n = "ext-" + std::to_string(i);
                const std::string c = "EXT" + std::to_string(i);
                CHECK(server.add_acceptor({n, "L", "GW", c}, static_cast<std::size_t>(i & 1)).ok());
                CHECK(server.remove_session(n).ok());
            }
            mgmt_done.store(true, std::memory_order_release);
        });

        nf::EngineConfig ccfg = scfg.base;
        ccfg.storage.directory = std::filesystem::path(dir.path) / "cli";
        auto client = nf::Engine<nf::FlatSchema, nf::Inline>::create(ccfg).value();
        CHECK(client.on_message([](auto&, const auto&) { return nf::Status::success(); }).ok());
        CHECK(client.add_initiator({"c1", "C1", "GW", {"127.0.0.1", port}}).ok());
        CHECK(client.start().ok());
        while (!ready1.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            (void)client.poll_once(1);
        }
        CHECK(ready1.load(std::memory_order_acquire));
        CHECK(client.add_initiator({"c0", "C0", "GW", {"127.0.0.1", port}}).ok());
        while ((returned.load(std::memory_order_acquire) < 2 || !mgmt_done.load(std::memory_order_acquire)) &&
               std::chrono::steady_clock::now() < deadline) {
            (void)client.poll_once(1);
        }
        CHECK(returned.load(std::memory_order_acquire) == 2);
        CHECK(mgmt_done.load(std::memory_order_acquire));
        CHECK(inline_add_rejected.load(std::memory_order_acquire));

        client.request_stop();
        while (client.running()) (void)client.poll_once(1);
        mgmt_t.join();
        server.request_stop();
        srv_t.join();
    }

    // F3: Concurrent TelemetryWriter slot reuse + in-process & second-mapping TelemetryReader
    //     never observes torn or mixed identities / counters.
    {
        TempDir dir;
        const auto tel_path = std::filesystem::path(dir.path) / "seqlock.nfxt";
        const std::string name_a(100, 'A');
        const std::string name_b(100, 'B');
        auto writer = nf::TelemetryWriter::create(tel_path, 1).value();
        auto* slot = writer->register_session(name_a, "LOCAL_A", "REMOTE_A");
        CHECK(slot != nullptr);
        slot->inbound_frames.store(111, std::memory_order_relaxed);

        auto reader1 = nf::TelemetryReader::open(tel_path).value();
        auto reader2 = nf::TelemetryReader::open(tel_path).value();
        std::atomic<bool> go{false}, stop{false};
        std::atomic<std::uint64_t> bad{0}, seen{0};

        auto reader_fn = [&](const nf::TelemetryReader& r) {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            while (!stop.load(std::memory_order_acquire)) {
                for (const auto& snap : r.read_all()) {
                    seen.fetch_add(1, std::memory_order_relaxed);
                    const bool ok_a = snap.name == name_a && snap.local_comp_id == "LOCAL_A" &&
                                      snap.remote_comp_id == "REMOTE_A" &&
                                      (snap.inbound_frames == 0 || snap.inbound_frames == 111);
                    const bool ok_b = snap.name == name_b && snap.local_comp_id == "LOCAL_B" &&
                                      snap.remote_comp_id == "REMOTE_B" &&
                                      (snap.inbound_frames == 0 || snap.inbound_frames == 222);
                    if (!ok_a && !ok_b) {
                        bad.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        };

        std::thread r1(reader_fn, std::cref(reader1));
        std::thread r2(reader_fn, std::cref(reader2));
        go.store(true, std::memory_order_release);
        for (int i = 0; i < 15'000; ++i) {
            writer->retire_session(slot);
            writer->release_session(slot);
            const bool is_b = (i & 1) == 0;
            slot = writer->register_session(is_b ? name_b : name_a,
                                            is_b ? "LOCAL_B" : "LOCAL_A",
                                            is_b ? "REMOTE_B" : "REMOTE_A");
            CHECK(slot != nullptr);
            slot->inbound_frames.store(is_b ? 222 : 111, std::memory_order_relaxed);
            if ((i & 63) == 0) std::this_thread::yield();
        }
        stop.store(true, std::memory_order_release);
        r1.join();
        r2.join();
        CHECK(seen.load() > 0);
        CHECK(bad.load() == 0);
    }

    // F4: Same-day & same-week long-gap chained windows stay grouped; reversed contiguous midnight still merges.
    {
        nf::SessionSchedule day_long{};
        day_long.enabled = true;
        day_long.timezone = "UTC";
        day_long.windows = {
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 9U * 3600U, 10U * 3600U, 1),
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 21U * 3600U, 23U * 3600U, 1),
        };
        CHECK(day_long.validate().ok());
        const auto d3_am = day_long.window_id(utc_tp(2026, 12, 3, 9, 30, 0));
        const auto d3_pm = day_long.window_id(utc_tp(2026, 12, 3, 22, 0, 0));
        const auto d4_am = day_long.window_id(utc_tp(2026, 12, 4, 9, 30, 0));
        CHECK(d3_am != 0 && d3_am == d3_pm && d4_am != 0 && d4_am != d3_am);

        nf::SessionSchedule wk_long{};
        wk_long.enabled = true;
        wk_long.timezone = "UTC";
        wk_long.windows = {
            nf::ScheduleWindow::weekly(1, 9U * 3600U, 1, 10U * 3600U, 1),
            nf::ScheduleWindow::weekly(5, 21U * 3600U, 5, 23U * 3600U, 1),
        };
        CHECK(wk_long.validate().ok());
        const auto mon_am = wk_long.window_id(utc_tp(2026, 11, 30, 9, 30, 0));
        const auto fri_pm = wk_long.window_id(utc_tp(2026, 12, 4, 22, 0, 0));
        const auto next_mon = wk_long.window_id(utc_tp(2026, 12, 7, 9, 30, 0));
        CHECK(mon_am != 0 && mon_am == fri_pm && next_mon != 0 && next_mon != mon_am);

        // Reversed contiguous cross-midnight segments still merge into one trading day.
        nf::SessionSchedule rev_mid{};
        rev_mid.enabled = true;
        rev_mid.timezone = "UTC";
        rev_mid.windows = {
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 0U, 2U * 3600U, 1),
            nf::ScheduleWindow::daily(nf::all_weekdays_mask, 22U * 3600U, 24U * 3600U, 1),
        };
        CHECK(rev_mid.validate().ok());
        CHECK(rev_mid.window_id(utc_tp(2026, 12, 3, 23, 0, 0)) ==
              rev_mid.window_id(utc_tp(2026, 12, 4, 1, 0, 0)));
    }

    // F5: TelemetryWriter move constructor & move assignment preserve and reset free_slots_.
    {
        TempDir dir;
        auto w1 = nf::TelemetryWriter::create(std::filesystem::path(dir.path) / "m1.nfxt", 1).value();
        auto* s1 = w1->register_session("old", "A", "B");
        CHECK(s1 != nullptr);
        w1->retire_session(s1);
        w1->release_session(s1);

        nf::TelemetryWriter moved_ctor(std::move(*w1));
        CHECK(w1->register_session("should_fail", "A", "B") == nullptr);
        auto* s2 = moved_ctor.register_session("new1", "A", "B");
        CHECK(s2 != nullptr);

        // Move assignment between different-capacity writers (cap=4 -> cap=1) clears old free list.
        auto w_big = nf::TelemetryWriter::create(std::filesystem::path(dir.path) / "m4.nfxt", 4).value();
        auto* b0 = w_big->register_session("b0", "A", "B");
        auto* b1 = w_big->register_session("b1", "A", "B");
        auto* b2 = w_big->register_session("b2", "A", "B");
        auto* b3 = w_big->register_session("b3", "A", "B");
        CHECK(b0 && b1 && b2 && b3);
        w_big->retire_session(b2);
        w_big->release_session(b2);

        auto w_small = nf::TelemetryWriter::create(std::filesystem::path(dir.path) / "m1b.nfxt", 1).value();
        auto* sm0 = w_small->register_session("sm0", "A", "B");
        CHECK(sm0 != nullptr);
        w_small->retire_session(sm0);
        w_small->release_session(sm0);

        // Move w_small (cap=1, free={0}) into w_big (cap=4, free={2}): target must now have cap=1, free={0}.
        *w_big = std::move(*w_small);
        CHECK(w_big->register_session("fit0", "A", "B") != nullptr);
        CHECK(w_big->register_session("overflow", "A", "B") == nullptr);
    }

    if (g_failures == 0) std::cout << "[PASS] follow-up review regressions F2 (Sharded Inline remove), F3 (Telemetry seqlock), F4 (long-gap chained schedule), F5 (TelemetryWriter move)\n";
}

} // namespace

int main() {
    test_timezone_and_chained_schedules();
    test_accept_filtering_and_rate_limiting();
    test_dynamic_session_lifecycle_engine();
    test_sharded_handshake_isolation_and_dynamic_sessions();
    test_review_r1_r6_r7_r8_regressions();
    test_second_review_regressions();
    test_followup_review_regressions();
    return g_failures == 0 ? 0 : 1;
}
