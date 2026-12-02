#include <nimblefix/engine.hpp>
#include <nimblefix/fix44_sample.hpp>
#include <nimblefix/settings.hpp>
#include <nimblefix/sharded_engine.hpp>

#include <atomic>
#include <chrono>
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
    CHECK(trading_tids.size() == 2); // Both trading shards processed their sessions independently!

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

} // namespace

int main() {
    test_timezone_and_chained_schedules();
    test_accept_filtering_and_rate_limiting();
    test_dynamic_session_lifecycle_engine();
    test_sharded_handshake_isolation_and_dynamic_sessions();
    return g_failures == 0 ? 0 : 1;
}
