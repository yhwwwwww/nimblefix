#include <nimblefix/dynamic_message.hpp>
#include <nimblefix/engine.hpp>
#include <nimblefix/journal.hpp>
#include <nimblefix/sharded_engine.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <unistd.h>

namespace nf = nimblefix;
using namespace std::chrono_literals;

namespace {

[[nodiscard]] bool is_transport_envelope_tag(std::uint32_t tag) noexcept {
    switch (tag) {
    case nf::tag::begin_string:
    case nf::tag::body_length:
    case nf::tag::msg_type:
    case nf::tag::msg_seq_num:
    case nf::tag::sender_comp_id:
    case nf::tag::target_comp_id:
    case nf::tag::sending_time:
    case nf::tag::poss_dup_flag:
    case nf::tag::poss_resend:
    case nf::tag::orig_sending_time:
    case nf::tag::last_msg_seq_num_processed:
    case nf::tag::check_sum:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] std::string_view find_tag(const nf::FlatMessageView& msg, std::uint32_t tag) noexcept {
    const auto res = msg.find_unique(tag);
    return res.ok() ? res.value().value : std::string_view{};
}

// Re-encodes business fields from an incoming FlatMessageView into a dynamic outbound message,
// stripping session-layer envelope tags so the target session stamps its own CompIDs and SeqNum.
[[nodiscard]] nf::Result<nf::DynamicMessage> clone_business_body(const nf::FlatMessageView& msg) {
    const auto mtype = find_tag(msg, nf::tag::msg_type);
    if (mtype.empty()) return nf::Status{nf::ErrorCode::missing_field, nf::tag::msg_type};
    nf::DynamicMessage out{mtype};
    for (const auto& f : msg.fields()) {
        if (is_transport_envelope_tag(f.tag)) continue;
        const auto st = out.set(f.tag, f.value);
        if (st.code == nf::ErrorCode::managed_field) continue;
        if (!st.ok()) return st;
    }
    return out;
}

struct RouteRule {
    std::string ex_destination; // Tag 100 match (if non-empty)
    std::string symbol_prefix;  // Tag 55 prefix fallback (if non-empty)
    std::string venue_session;
};

class OrderRouter {
public:
    explicit OrderRouter(std::vector<RouteRule> rules, std::string default_venue)
        : rules_(std::move(rules)), default_venue_(std::move(default_venue)) {}

    void register_client(std::string name, nf::Sender<nf::FlatSchema> sender) {
        std::lock_guard lock(mu_);
        clients_.emplace(std::move(name), std::move(sender));
    }

    void register_venue(std::string name, nf::Sender<nf::FlatSchema> sender) {
        std::lock_guard lock(mu_);
        venues_.emplace(std::move(name), std::move(sender));
    }

    [[nodiscard]] nf::Status route_from_client(const std::string& client_session,
                                               const nf::FlatMessageView& msg) {
        const auto mtype = find_tag(msg, nf::tag::msg_type);
        if (mtype != "D" && mtype != "F" && mtype != "G") {
            return nf::Status::success();
        }
        const auto cl_ord_id = find_tag(msg, 11);
        if (cl_ord_id.empty()) {
            return nf::Status{nf::ErrorCode::missing_field, 11};
        }
        const auto ex_dest = find_tag(msg, 100);
        const auto symbol = find_tag(msg, 55);
        const std::string venue_name = select_venue(ex_dest, symbol);

        auto body = clone_business_body(msg);
        if (!body.ok()) return body.status();

        nf::Sender<nf::FlatSchema> venue_sender{};
        {
            std::lock_guard lock(mu_);
            cl_ord_to_client_[std::string{cl_ord_id}] = client_session;
            const auto it = venues_.find(venue_name);
            if (it == venues_.end()) {
                return nf::Status{nf::ErrorCode::not_ready};
            }
            venue_sender = it->second;
        }
        const auto sent = venue_sender.send(body.value());
        if (!sent.ok()) return sent.status();
        routed_orders_.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    }

    [[nodiscard]] nf::Status route_from_venue(const nf::FlatMessageView& msg) {
        const auto mtype = find_tag(msg, nf::tag::msg_type);
        if (mtype != "8" && mtype != "9") {
            return nf::Status::success();
        }
        const auto cl_ord_id = find_tag(msg, 11);
        if (cl_ord_id.empty()) return nf::Status::success();

        auto body = clone_business_body(msg);
        if (!body.ok()) return body.status();

        nf::Sender<nf::FlatSchema> client_sender{};
        {
            std::lock_guard lock(mu_);
            const auto cit = cl_ord_to_client_.find(std::string{cl_ord_id});
            if (cit == cl_ord_to_client_.end()) return nf::Status::success();
            const auto sit = clients_.find(cit->second);
            if (sit == clients_.end()) return nf::Status{nf::ErrorCode::not_ready};
            client_sender = sit->second;
        }
        const auto sent = client_sender.send(body.value());
        if (!sent.ok()) return sent.status();
        routed_reports_.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    }

    [[nodiscard]] std::uint64_t routed_orders() const noexcept {
        return routed_orders_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t routed_reports() const noexcept {
        return routed_reports_.load(std::memory_order_relaxed);
    }

private:
    [[nodiscard]] std::string select_venue(std::string_view ex_dest,
                                           std::string_view symbol) const {
        for (const auto& rule : rules_) {
            if (!rule.ex_destination.empty() && ex_dest == rule.ex_destination) {
                return rule.venue_session;
            }
            if (!rule.symbol_prefix.empty() && symbol.starts_with(rule.symbol_prefix)) {
                return rule.venue_session;
            }
        }
        return default_venue_;
    }

    std::vector<RouteRule> rules_;
    std::string default_venue_;
    std::mutex mu_;
    std::unordered_map<std::string, nf::Sender<nf::FlatSchema>> clients_;
    std::unordered_map<std::string, nf::Sender<nf::FlatSchema>> venues_;
    std::unordered_map<std::string, std::string> cl_ord_to_client_;
    std::atomic<std::uint64_t> routed_orders_{0};
    std::atomic<std::uint64_t> routed_reports_{0};
};

// Out-of-band DropCopy sidecar: tails router journals O_RDONLY with zero lock or I/O
// impact on the trading hot path, capturing every outbound ExecutionReport (35=8).
class DropCopySidecar {
public:
    struct CapturedExecution {
        std::string session_name;
        std::string cl_ord_id;
        std::string symbol;
        std::string exec_id;
    };

    explicit DropCopySidecar(std::filesystem::path store_dir)
        : store_dir_(std::move(store_dir)) {}

    void start() {
        stop_.store(false, std::memory_order_release);
        worker_ = std::thread([this] { run(); });
    }

    void stop() {
        stop_.store(true, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
    }

    [[nodiscard]] std::size_t captured_count() const {
        std::lock_guard lock(mu_);
        return captured_.size();
    }

    [[nodiscard]] std::vector<CapturedExecution> snapshot() const {
        std::lock_guard lock(mu_);
        return captured_;
    }

private:
    void run() {
        std::map<std::string, nf::JournalTailer> tailers;
        std::vector<nf::FieldView> scratch(256);

        while (!stop_.load(std::memory_order_acquire)) {
            bool any_progress = false;

            // Auto-discover any session.nfxj files under <store_dir>/sessions/.
            std::error_code ec;
            const auto sessions_root = store_dir_ / "sessions";
            if (std::filesystem::exists(sessions_root, ec)) {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(sessions_root, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    if (entry.path().filename() != "session.nfxj") continue;
                    const std::string p = entry.path().string();
                    if (tailers.contains(p)) continue;
                    nf::JournalTailerConfig cfg{};
                    cfg.path = p;
                    auto opened = nf::JournalTailer::open(cfg);
                    if (opened.ok()) {
                        tailers.emplace(p, std::move(opened).value());
                    }
                }
            }

            for (auto& [path_str, tailer] : tailers) {
                for (;;) {
                    nf::JournalRecord rec{};
                    const auto st = tailer.next(rec);
                    if (st.code == nf::ErrorCode::need_more) break;
                    if (!st.ok()) break;
                    any_progress = true;
                    if (rec.kind != nf::RecordKind::outbound) continue;
                    nf::FrameView frame{};
                    if (!nf::inspect_frame(rec.payload, frame).ok()) continue;
                    nf::FlatMessageView flat{};
                    if (!nf::parse_flat(frame, scratch, flat).ok()) continue;
                    if (find_tag(flat, nf::tag::msg_type) != "8") continue;
                    const auto target = find_tag(flat, nf::tag::target_comp_id);
                    if (!target.starts_with("CLIENT_")) continue;
                    CapturedExecution ex{
                        std::string{target},
                        std::string{find_tag(flat, 11)},
                        std::string{find_tag(flat, 55)},
                        std::string{find_tag(flat, 17)},
                    };
                    std::lock_guard lock(mu_);
                    captured_.push_back(std::move(ex));
                }
            }
            if (!any_progress) {
                std::this_thread::sleep_for(5ms);
            }
        }
    }

    std::filesystem::path store_dir_;
    std::atomic<bool> stop_{false};
    std::thread worker_;
    mutable std::mutex mu_;
    std::vector<CapturedExecution> captured_;
};

template <class Pred>
bool wait_until(Pred&& pred, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

int run_self_test() {
    const auto base = std::filesystem::temp_directory_path() /
                      ("nimblefix-router-dropcopy-" + std::to_string(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code e;
            std::filesystem::remove_all(dir, e);
        }
    } cleanup{base};

    // 1. Start two simulated upstream execution venues (VENUE_US and VENUE_EU).
    auto make_venue = [&](const std::string& name, const std::string& comp_id,
                          std::atomic<std::uint64_t>& fill_counter) {
        nf::EngineConfig cfg{};
        cfg.storage.directory = base / name;
        auto eng = nf::Engine<nf::FlatSchema, nf::Inline>::create(cfg).value();
        (void)eng.on_message([comp_id, &fill_counter](nf::SessionContext& ctx,
                                                      const nf::FlatMessageView& msg) {
            if (find_tag(msg, nf::tag::msg_type) != "D") return nf::Status::success();
            const auto seq = fill_counter.fetch_add(1, std::memory_order_relaxed) + 1;
            const auto side = find_tag(msg, 54);
            const auto qty = find_tag(msg, 38);
            auto exec = nf::message<"8">()
                            .set<37>(comp_id + "-ORD-" + std::to_string(seq))
                            .set<17>(comp_id + "-EXEC-" + std::to_string(seq))
                            .set<11>(find_tag(msg, 11))
                            .set<150>('2') // Fill
                            .set<39>('2')  // Filled
                            .set<55>(find_tag(msg, 55))
                            .set<54>(side.empty() ? '1' : side.front())
                            .set<151>(0)
                            .set<14>(qty.empty() ? "100" : qty)
                            .set<6>("150.25")
                            .set<60>("20261202-12:00:00.000");
            return ctx.send(exec).status();
        });
        (void)eng.add_listener({.name = "l", .endpoint = {"127.0.0.1", 0}});
        (void)eng.add_acceptor({.name = "router", .listener = "l",
                                .local_comp_id = comp_id, .remote_comp_id = "ROUTER"});
        return eng;
    };

    std::atomic<std::uint64_t> us_fills{0};
    std::atomic<std::uint64_t> eu_fills{0};
    auto venue_us = make_venue("venue-us", "VENUE_US", us_fills);
    auto venue_eu = make_venue("venue-eu", "VENUE_EU", eu_fills);

    std::thread venue_us_thread([&] { (void)venue_us.run(); });
    std::thread venue_eu_thread([&] { (void)venue_eu.run(); });

    nf::TcpEndpoint us_ep{};
    nf::TcpEndpoint eu_ep{};
    if (!wait_until([&] {
            const auto r1 = venue_us.listener_endpoint("l");
            const auto r2 = venue_eu.listener_endpoint("l");
            if (r1.ok() && r2.ok()) {
                us_ep = r1.value();
                eu_ep = r2.value();
                return true;
            }
            return false;
        }, 5000ms)) {
        std::cerr << "venues failed to bind\n";
        venue_us.request_stop();
        venue_eu.request_stop();
        venue_us_thread.join();
        venue_eu_thread.join();
        return 1;
    }

    // 2. Start ShardedEngine FIX Router (2 shards + isolated handshake shard).
    const auto router_store = base / "router";
    nf::ShardedEngineConfig rcfg{};
    rcfg.base.storage.directory = router_store;
    rcfg.shard_count = 2;
    rcfg.isolate_handshakes = true;
    auto router_eng = nf::ShardedEngine<nf::FlatSchema, nf::Inline>::create(rcfg).value();

    OrderRouter router(
        {
            RouteRule{"NASDAQ", "", "venue-us"},
            RouteRule{"NYSE", "", "venue-us"},
            RouteRule{"LSE", "", "venue-eu"},
            RouteRule{"XETRA", "", "venue-eu"},
            RouteRule{"", "EU.", "venue-eu"},
        },
        "venue-us");

    std::atomic<std::uint64_t> router_active{0};
    (void)router_eng.on_error([](const nf::ErrorEvent& ev) {
        std::cerr << "[router error] " << ev.format() << '\n';
    });
    (void)router_eng.on_session_active([&](nf::SessionContext&) {
        router_active.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    });
    (void)router_eng.on_message([&](nf::SessionContext& ctx, const nf::FlatMessageView& msg) {
        const std::string sname{ctx.session_name()};
        if (sname == "venue-us" || sname == "venue-eu") {
            return router.route_from_venue(msg);
        }
        return router.route_from_client(sname, msg);
    });

    (void)router_eng.add_listener({.name = "clients", .endpoint = {"127.0.0.1", 0}});
    auto h_ca = router_eng.add_acceptor({.name = "client-a", .listener = "clients",
                                         .local_comp_id = "ROUTER", .remote_comp_id = "CLIENT_A"}).value();
    auto h_cb = router_eng.add_acceptor({.name = "client-b", .listener = "clients",
                                         .local_comp_id = "ROUTER", .remote_comp_id = "CLIENT_B"}).value();
    auto h_vu = router_eng.add_initiator({.name = "venue-us", .sender_comp_id = "ROUTER",
                                          .target_comp_id = "VENUE_US", .endpoint = us_ep}).value();
    auto h_ve = router_eng.add_initiator({.name = "venue-eu", .sender_comp_id = "ROUTER",
                                          .target_comp_id = "VENUE_EU", .endpoint = eu_ep}).value();

    router.register_client("client-a", h_ca.sender());
    router.register_client("client-b", h_cb.sender());
    router.register_venue("venue-us", h_vu.sender());
    router.register_venue("venue-eu", h_ve.sender());

    std::thread router_thread([&] { (void)router_eng.run(); });

    nf::TcpEndpoint router_ep{};
    if (!wait_until([&] {
            const auto r = router_eng.listener_endpoint("clients");
            if (r.ok()) {
                router_ep = r.value();
                return true;
            }
            return false;
        }, 5000ms)) {
        std::cerr << "router failed to bind\n";
        return 1;
    }

    // 3. Start out-of-band DropCopy Sidecar tailing all client journals O_RDONLY.
    DropCopySidecar dropcopy(router_store);
    dropcopy.start();

    // 4. Start two FIX clients sending orders across both venues.
    std::atomic<std::uint64_t> client_a_fills{0};
    std::atomic<std::uint64_t> client_b_fills{0};
    std::atomic<std::uint64_t> clients_active{0};

    nf::EngineConfig ccfg{};
    ccfg.storage.directory = base / "clients";
    auto clients_eng = nf::Engine<nf::FlatSchema, nf::Inline>::create(ccfg).value();
    (void)clients_eng.on_session_active([&](nf::SessionContext&) {
        clients_active.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    });
    (void)clients_eng.on_message([&](nf::SessionContext& ctx, const nf::FlatMessageView& msg) {
        if (find_tag(msg, nf::tag::msg_type) != "8") return nf::Status::success();
        if (ctx.session_name() == "client-a") client_a_fills.fetch_add(1, std::memory_order_relaxed);
        else if (ctx.session_name() == "client-b") client_b_fills.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    });
    auto ca_handle = clients_eng.add_initiator({.name = "client-a", .sender_comp_id = "CLIENT_A",
                                                .target_comp_id = "ROUTER", .endpoint = router_ep}).value();
    auto cb_handle = clients_eng.add_initiator({.name = "client-b", .sender_comp_id = "CLIENT_B",
                                                .target_comp_id = "ROUTER", .endpoint = router_ep}).value();
    std::thread clients_thread([&] { (void)clients_eng.run(); });

    const bool all_up = wait_until([&] {
        return router_active.load() >= 4 && clients_active.load() >= 2;
    }, 8000ms);

    int rc = 0;
    if (!all_up) {
        std::cerr << "sessions did not become active in time (router=" << router_active.load()
                  << " clients=" << clients_active.load() << ")\n";
        rc = 1;
    } else {
        auto send_order = [](nf::Sender<nf::FlatSchema>& sender, std::string_view clid,
                             std::string_view sym, std::string_view ex_dest, std::uint32_t qty) {
            nf::DynamicMessage ord{"D"};
            if (!ord.set(11, clid).ok() || !ord.set(55, sym).ok() || !ord.set(54, '1').ok() ||
                !ord.set(38, qty).ok() || !ord.set(40, '2').ok() || !ord.set(44, "150.25").ok() ||
                !ord.set(60, "20261202-12:00:00.000").ok()) {
                return false;
            }
            if (!ex_dest.empty() && !ord.set(100, ex_dest).ok()) return false;
            return sender.send(ord).ok();
        };

        auto sa = ca_handle.sender();
        auto sb = cb_handle.sender();
        bool sent_ok =
            send_order(sa, "A-US-1", "AAPL", "NASDAQ", 100) &&
            send_order(sa, "A-US-2", "MSFT", "NYSE", 200) &&
            send_order(sa, "A-EU-1", "VOD.L", "LSE", 300) &&
            send_order(sa, "A-EU-2", "SAP.DE", "XETRA", 400) &&
            send_order(sb, "B-US-1", "NVDA", "NASDAQ", 150) &&
            send_order(sb, "B-US-2", "META", "NASDAQ", 250) &&
            send_order(sb, "B-EU-1", "EU.ASML", "", 350) &&
            send_order(sb, "B-EU-2", "AZN.L", "LSE", 450);

        const bool fills_done = sent_ok && wait_until([&] {
            return client_a_fills.load() == 4 && client_b_fills.load() == 4 &&
                   us_fills.load() == 4 && eu_fills.load() == 4 &&
                   dropcopy.captured_count() == 8;
        }, 8000ms);

        if (!fills_done) {
            std::cerr << "routing/dropcopy mismatch: sent_ok=" << sent_ok
                      << " routed_orders=" << router.routed_orders()
                      << " routed_reports=" << router.routed_reports()
                      << " us=" << us_fills.load() << " eu=" << eu_fills.load()
                      << " client_a=" << client_a_fills.load()
                      << " client_b=" << client_b_fills.load()
                      << " dropcopy=" << dropcopy.captured_count() << '\n';
            rc = 1;
        } else {
            const auto captured = dropcopy.snapshot();
            std::set<std::string> seen_ids;
            for (const auto& ex : captured) seen_ids.insert(ex.cl_ord_id);
            if (seen_ids.size() != 8) {
                std::cerr << "dropcopy did not capture 8 distinct ClOrdIDs\n";
                rc = 1;
            } else {
                std::cout << "Router & DropCopy self-test passed: routed_orders="
                          << router.routed_orders()
                          << " routed_reports=" << router.routed_reports()
                          << " venue_us=" << us_fills.load()
                          << " venue_eu=" << eu_fills.load()
                          << " dropcopy_captured=" << captured.size() << '\n';
            }
        }
    }

    dropcopy.stop();
    clients_eng.request_stop();
    router_eng.request_stop();
    venue_us.request_stop();
    venue_eu.request_stop();
    clients_thread.join();
    router_thread.join();
    venue_us_thread.join();
    venue_eu_thread.join();
    return rc;
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--self-test") return run_self_test();
        if (arg == "--help" || arg == "-h") {
            std::cout << "NimbleFIX Reference FIX Router & Out-of-Band DropCopy Gateway\n"
                      << "Usage: router-dropcopy-example --self-test\n"
                      << "Demonstrates:\n"
                      << "  - ShardedEngine<FlatSchema, Inline> with isolate_handshakes = true\n"
                      << "  - Tag-rule routing (ExDestination/Symbol -> VENUE_US / VENUE_EU)\n"
                      << "  - ClOrdID reverse routing of ExecutionReports back to clients\n"
                      << "  - Zero-hot-path-impact DropCopy sidecar via O_RDONLY JournalTailer\n";
            return 0;
        }
    }
    return run_self_test();
}
