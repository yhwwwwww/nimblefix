#include <nimblefix/engine.hpp>
#include <nimblefix/ha_replication.hpp>
#include <nimblefix/journal.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <map>
#include <thread>
#include <vector>

#include <unistd.h>

namespace nf = nimblefix;
namespace ha = nimblefix::ha;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #cond << '\n';          \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (false)

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(std::string_view tag) {
        path = std::filesystem::temp_directory_path() /
               ("nimblefix-ha-test-" + std::string{tag} + "-" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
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

std::string make_dummy_frame(std::string_view tag_label, std::uint64_t seq) {
    return "8=FIX.4.4\x01" "9=42\x01" "35=D\x01" "34=" + std::to_string(seq) +
           "\x01" "49=A\x01" "56=B\x01" "11=" + std::string{tag_label} + "-" +
           std::to_string(seq) + "\x01" "10=000\x01";
}

// Test 1: Async replication across segment rotation, GapFill next_seq jump, outbound dependency,
// epoch_reset, Standby reconnect idempotency, and promote().
void test_async_rotation_epoch_and_reconnect() {
    TempDir tmp("async");
    const std::string key = ha::session_key(nf::FixVersion::fix44, "NODE_A", "VENUE");
    const auto p_path = tmp.path / "primary" / "session.nfxj";
    const auto s_path = tmp.path / "standby" / "session.nfxj";

    const std::string p_str = p_path.string();
    nf::JournalConfig pcfg{};
    pcfg.path = p_str;
    pcfg.session_key = key;
    pcfg.capacity_bytes = 4U * 1024U * 1024U;
    pcfg.segment_bytes = 8192; // Small segments to force multi-segment rotation!
    pcfg.max_records = 4096;

    auto p_opened = nf::Journal::open(pcfg);
    CHECK(p_opened.ok());
    auto p_journal = std::move(p_opened).value();

    // Start Primary replicator in async mode.
    ha::PrimaryReplicationConfig prcfg{};
    prcfg.journal_path = p_path;
    prcfg.session_key = key;
    prcfg.bind_host = "127.0.0.1";
    prcfg.bind_port = 0;
    prcfg.mode = ha::ReplicationMode::async;
    auto primary_res = ha::JournalReplicationPrimary::start(prcfg);
    CHECK(primary_res.ok());
    auto primary = std::move(primary_res).value();
    CHECK(primary.bound_endpoint().port > 0);

    // Start Standby replicator with different segment_bytes to prove offset-independence!
    ha::StandbyReplicationConfig srcfg{};
    srcfg.journal_path = s_path;
    srcfg.session_key = key;
    srcfg.primary_endpoint = primary.bound_endpoint();
    srcfg.capacity_bytes = 4U * 1024U * 1024U;
    srcfg.segment_bytes = 16384;
    srcfg.max_records = 4096;
    auto standby_res = ha::JournalReplicationStandby::start(srcfg);
    CHECK(standby_res.ok());
    auto standby = std::move(standby_res).value();

    // Append 60 inbound + delivery + outbound records (triggering multiple segment rotations).
    for (std::uint64_t i = 1; i <= 60; ++i) {
        const auto in_payload = make_dummy_frame("IN", i);
        auto in_rec = p_journal.append(nf::RecordKind::inbound, i, 0, 0, in_payload, i + 1);
        CHECK(in_rec.ok());
        const auto out_payload = make_dummy_frame("OUT", i);
        auto out_rec = p_journal.append(nf::RecordKind::outbound, i, 1000 + i, in_rec.value().id, out_payload, 0);
        CHECK(out_rec.ok());
        auto del_rec = p_journal.append(nf::RecordKind::delivery, i, 0, in_rec.value().id, {}, 0);
        CHECK(del_rec.ok());
        if (p_journal.needs_maintenance()) (void)p_journal.poll_maintenance();
    }
    // Simulate inbound SequenceReset-GapFill jumping next_inbound_seq from 61 to 70.
    {
        const auto gf_payload = make_dummy_frame("GAPFILL", 61);
        auto gf = p_journal.append(nf::RecordKind::inbound, 61, 0, 0, gf_payload, 70);
        CHECK(gf.ok());
    }

    CHECK(primary.wait_caught_up(5000).ok());

    // Stop Standby and restart it (simulating Standby restart / reconnect) — verify idempotent resume.
    standby.stop();
    auto standby2_res = ha::JournalReplicationStandby::start(srcfg);
    CHECK(standby2_res.ok());
    auto standby2 = std::move(standby2_res).value();
    CHECK(primary.wait_caught_up(5000).ok());

    // Trigger an Epoch Reset on Primary and append epoch-2 records!
    CHECK(p_journal.begin_epoch("daily eod reset").ok());
    {
        const auto in2 = make_dummy_frame("EP2-IN", 1);
        auto r_in2 = p_journal.append(nf::RecordKind::inbound, 1, 0, 0, in2, 2);
        CHECK(r_in2.ok());
        const auto out2 = make_dummy_frame("EP2-OUT", 1);
        auto r_out2 = p_journal.append(nf::RecordKind::outbound, 1, 2001, r_in2.value().id, out2, 0);
        CHECK(r_out2.ok());
        auto r_del2 = p_journal.append(nf::RecordKind::delivery, 1, 0, r_in2.value().id, {}, 0);
        CHECK(r_del2.ok());
        const auto out3 = make_dummy_frame("EP2-OUT", 2);
        auto r_out3 = p_journal.append(nf::RecordKind::outbound, 2, 2002, 0, out3, 0);
        CHECK(r_out3.ok());
    }

    CHECK(primary.wait_replicated_outbound(2, 2, 5000).ok());
    CHECK(primary.wait_caught_up(5000).ok());

    // Promote Standby and verify exact journal parity!
    auto promoted = standby2.promote();
    CHECK(promoted.ok());
    CHECK(promoted.value().epoch == 2);
    CHECK(promoted.value().next_inbound_seq == 2);
    CHECK(promoted.value().next_outbound_seq == 3);
    CHECK(promoted.value().completed_inbound_seq == 1);

    // Double promote must be rejected.
    CHECK(!standby2.promote().ok());

    // Reopen promoted Standby journal directly as a normal writer (verifying LOCK_EX was released).
    const std::string s_str = s_path.string();
    nf::JournalConfig scfg{};
    scfg.path = s_str;
    scfg.session_key = key;
    scfg.capacity_bytes = 4U * 1024U * 1024U;
    scfg.segment_bytes = 16384;
    scfg.max_records = 4096;
    auto reopened = nf::Journal::open(scfg);
    CHECK(reopened.ok());
    const auto& sj = reopened.value();
    CHECK(sj.checkpoint().epoch == 2);
    CHECK(sj.next_inbound_seq() == 2);
    CHECK(sj.next_outbound_seq() == 3);
    CHECK(sj.completed_inbound_seq() == 1);
    const auto* out2_rec = sj.find_outbound(2);
    CHECK(out2_rec != nullptr && out2_rec->payload == make_dummy_frame("EP2-OUT", 2));

    primary.stop();
}

// Test 2: Sync-Ack mode + session_key mismatch rejection.
void test_sync_ack_and_identity_validation() {
    TempDir tmp("sync");
    const std::string key = ha::session_key(nf::FixVersion::fix44, "SYNC_P", "VENUE");
    const auto p_path = tmp.path / "primary" / "session.nfxj";
    const auto s_path = tmp.path / "standby" / "session.nfxj";
    const std::string p_str = p_path.string();

    nf::JournalConfig pcfg{};
    pcfg.path = p_str;
    pcfg.session_key = key;
    auto p_journal = nf::Journal::open(pcfg).value();

    ha::PrimaryReplicationConfig prcfg{};
    prcfg.journal_path = p_path;
    prcfg.session_key = key;
    prcfg.bind_host = "127.0.0.1";
    prcfg.bind_port = 0;
    prcfg.mode = ha::ReplicationMode::sync_ack;
    auto primary = ha::JournalReplicationPrimary::start(prcfg).value();
    CHECK(primary.mode() == ha::ReplicationMode::sync_ack);

    // Append outbound seq 1 with NO Standby connected -> require_sync_ack must time out!
    CHECK(p_journal.append(nf::RecordKind::outbound, 1, 101, 0, make_dummy_frame("SYNC", 1), 0).ok());
    const auto timeout_st = primary.require_sync_ack(1, 1, 80);
    CHECK(!timeout_st.ok());
    CHECK(timeout_st.code == nf::ErrorCode::write_stalled);

    // Connect a Standby with WRONG session_key -> must be rejected with identity_mismatch.
    {
        ha::StandbyReplicationConfig bad_cfg{};
        bad_cfg.journal_path = tmp.path / "bad_standby" / "session.nfxj";
        bad_cfg.session_key = ha::session_key(nf::FixVersion::fix44, "WRONG", "VENUE");
        bad_cfg.primary_endpoint = primary.bound_endpoint();
        bad_cfg.reconnect_delay_ms = 200;
        auto bad_standby = ha::JournalReplicationStandby::start(bad_cfg).value();
        CHECK(wait_until([&] {
            return bad_standby.status().last_error.code == nf::ErrorCode::identity_mismatch;
        }, 3000ms));
        bad_standby.stop();
    }

    // Connect valid Standby -> require_sync_ack(1, 1) succeeds promptly!
    ha::StandbyReplicationConfig srcfg{};
    srcfg.journal_path = s_path;
    srcfg.session_key = key;
    srcfg.primary_endpoint = primary.bound_endpoint();
    auto standby = ha::JournalReplicationStandby::start(srcfg).value();

    CHECK(primary.require_sync_ack(1, 1, 3000).ok());

    // Append outbound seq 2 and wait synchronously for replica ack.
    auto rec2 = p_journal.append(nf::RecordKind::outbound, 2, 102, 0, make_dummy_frame("SYNC", 2), 0);
    CHECK(rec2.ok());
    CHECK(primary.require_sync_ack(1, 2, 3000).ok());
    CHECK(primary.wait_replicated_record(rec2.value().id, 3000).ok());

    auto promo = standby.promote();
    CHECK(promo.ok());
    CHECK(promo.value().next_outbound_seq == 3);
    primary.stop();
}

// Test 3: End-to-End Live FIX Primary-Standby Failover + Symmetric Role Swap & Failback (A -> B -> A).
void test_live_fix_failover_and_symmetric_failback() {
    TempDir tmp("e2e");
    const auto dir_venue = tmp.path / "venue";
    const auto dir_a = tmp.path / "node_a";
    const auto dir_b = tmp.path / "node_b";

    const std::string key = ha::session_key(nf::FixVersion::fix44, "TRADER", "VENUE");
    const auto jpath_a = ha::session_journal_path(dir_a, key);
    const auto jpath_b = ha::session_journal_path(dir_b, key);

    // Start live FIX 4.4 Venue acceptor (persists sequences across trader failovers!).
    std::atomic<std::uint64_t> venue_orders{0};
    nf::EngineConfig vcfg{};
    vcfg.storage.directory = dir_venue;
    auto venue = nf::Engine<nf::FlatSchema, nf::Inline>::create(vcfg).value();
    CHECK(venue.on_message([&](nf::SessionContext& ctx, const nf::FlatMessageView& msg) {
        const auto mt = msg.find_unique(nf::tag::msg_type);
        if (!mt.ok() || mt.value().value != "D") return nf::Status::success();
        const auto n = venue_orders.fetch_add(1, std::memory_order_relaxed) + 1;
        const auto clid = msg.find_unique(11).value().value;
        const auto sym = msg.find_unique(55).value().value;
        auto exec = nf::message<"8">()
                        .set<37>("VORD-" + std::to_string(n))
                        .set<17>("VEXEC-" + std::to_string(n))
                        .set<11>(clid)
                        .set<150>('2')
                        .set<39>('2')
                        .set<55>(sym)
                        .set<54>('1')
                        .set<151>(0)
                        .set<14>(100)
                        .set<6>("150.00")
                        .set<60>("20261202-12:00:00.000");
        return ctx.send(exec).status();
    }).ok());
    CHECK(venue.add_listener({.name = "main", .endpoint = {"127.0.0.1", 0}}).ok());
    CHECK(venue.add_acceptor({.name = "trader", .listener = "main",
                              .local_comp_id = "VENUE", .remote_comp_id = "TRADER"}).ok());

    std::thread venue_thread([&] { (void)venue.run(); });
    nf::TcpEndpoint venue_ep{};
    CHECK(wait_until([&] {
        const auto ep = venue.listener_endpoint("main");
        if (ep.ok()) {
            venue_ep = ep.value();
            return true;
        }
        return false;
    }, 5000ms));

    auto send_order = [](nf::Sender<nf::FlatSchema>& sender, std::string_view clid, std::string_view sym) {
        auto ord = nf::message<"D">()
                       .set<11>(clid)
                       .set<55>(sym)
                       .set<54>('1')
                       .set<38>(100)
                       .set<40>('2')
                       .set<44>("150.00")
                       .set<60>("20261202-12:00:00.000");
        return sender.send(ord).ok();
    };

    std::uint64_t seq_out_after_a = 0;
    std::uint64_t seq_in_after_a = 0;

    // ------------------------------------------------------------------------
    // Stage 1: Node A runs as live FIX Primary; Node B replicates A -> B.
    // ------------------------------------------------------------------------
    ha::JournalReplicationStandby standby_b;
    {
        std::atomic<std::uint64_t> a_active{0};
        std::atomic<std::uint64_t> a_execs{0};
        nf::EngineConfig acfg{};
        acfg.storage.directory = dir_a;
        auto eng_a = nf::Engine<nf::FlatSchema, nf::Inline>::create(acfg).value();
        CHECK(eng_a.on_session_active([&](nf::SessionContext&) {
            a_active.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());
        CHECK(eng_a.on_message([&](nf::SessionContext&, const nf::FlatMessageView& msg) {
            const auto mt = msg.find_unique(nf::tag::msg_type);
            if (mt.ok() && mt.value().value == "8") a_execs.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());
        auto h_a = eng_a.add_initiator({.name = "venue", .sender_comp_id = "TRADER",
                                        .target_comp_id = "VENUE", .endpoint = venue_ep}).value();
        std::thread a_thread([&] { (void)eng_a.run(); });

        // Start Primary A replicator + Standby B sink concurrently with live Engine A!
        ha::PrimaryReplicationConfig pr_a{};
        pr_a.journal_path = jpath_a;
        pr_a.session_key = key;
        pr_a.bind_host = "127.0.0.1";
        pr_a.bind_port = 0;
        auto primary_a = ha::JournalReplicationPrimary::start(pr_a).value();

        ha::StandbyReplicationConfig sb_cfg{};
        sb_cfg.journal_path = jpath_b;
        sb_cfg.session_key = key;
        sb_cfg.primary_endpoint = primary_a.bound_endpoint();
        standby_b = ha::JournalReplicationStandby::start(sb_cfg).value();

        CHECK(wait_until([&] { return a_active.load() >= 1; }, 5000ms));
        auto sender_a = h_a.sender();
        CHECK(send_order(sender_a, "ORD-A1", "AAPL"));
        CHECK(send_order(sender_a, "ORD-A2", "MSFT"));
        CHECK(send_order(sender_a, "ORD-A3", "NVDA"));
        CHECK(wait_until([&] { return a_execs.load() == 3; }, 5000ms));

        // Stop Node A cleanly (sends Logout and persists final records) and ensure Standby B catches up 100%.
        eng_a.request_stop();
        a_thread.join();
        const auto snap_a = eng_a.snapshot("venue").value();
        seq_in_after_a = snap_a.next_inbound_seq;
        seq_out_after_a = snap_a.next_outbound_seq;
        CHECK(seq_in_after_a >= 5);
        CHECK(seq_out_after_a >= 5);

        CHECK(primary_a.wait_replicated_outbound(1, seq_out_after_a - 1, 5000).ok());
        CHECK(primary_a.wait_replicated_inbound(1, seq_in_after_a - 1, 5000).ok());
        CHECK(primary_a.wait_caught_up(5000).ok());
        primary_a.stop();
    }

    // ------------------------------------------------------------------------
    // Stage 2: Promote Standby B -> Node B trades live -> Node A catches up B -> A!
    // ------------------------------------------------------------------------
    auto promo_b = standby_b.promote();
    CHECK(promo_b.ok());
    CHECK(promo_b.value().next_inbound_seq == seq_in_after_a);
    CHECK(promo_b.value().next_outbound_seq == seq_out_after_a);

    std::uint64_t seq_out_after_b = 0;
    std::uint64_t seq_in_after_b = 0;
    ha::JournalReplicationStandby standby_a;
    {
        std::atomic<std::uint64_t> b_active{0};
        std::atomic<std::uint64_t> b_execs{0};
        nf::EngineConfig bcfg{};
        bcfg.storage.directory = dir_b;
        auto eng_b = nf::Engine<nf::FlatSchema, nf::Inline>::create(bcfg).value();
        CHECK(eng_b.on_session_active([&](nf::SessionContext&) {
            b_active.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());
        CHECK(eng_b.on_message([&](nf::SessionContext&, const nf::FlatMessageView& msg) {
            const auto mt = msg.find_unique(nf::tag::msg_type);
            if (mt.ok() && mt.value().value == "8") b_execs.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());
        auto h_b = eng_b.add_initiator({.name = "venue", .sender_comp_id = "TRADER",
                                        .target_comp_id = "VENUE", .endpoint = venue_ep}).value();
        std::thread b_thread([&] { (void)eng_b.run(); });

        CHECK(wait_until([&] { return b_active.load() >= 1; }, 5000ms));
        auto sender_b = h_b.sender();
        CHECK(send_order(sender_b, "ORD-B1", "GOOG"));
        CHECK(send_order(sender_b, "ORD-B2", "META"));
        CHECK(send_order(sender_b, "ORD-B3", "AMZN"));
        CHECK(wait_until([&] { return b_execs.load() == 3; }, 5000ms));

        // Now Node A recovers and starts as a Standby Sink pointing at Node B (reverse B -> A catch-up!).
        ha::PrimaryReplicationConfig pr_b{};
        pr_b.journal_path = jpath_b;
        pr_b.session_key = key;
        pr_b.bind_host = "127.0.0.1";
        pr_b.bind_port = 0;
        auto primary_b = ha::JournalReplicationPrimary::start(pr_b).value();

        ha::StandbyReplicationConfig sa_cfg{};
        sa_cfg.journal_path = jpath_a;
        sa_cfg.session_key = key;
        sa_cfg.primary_endpoint = primary_b.bound_endpoint();
        standby_a = ha::JournalReplicationStandby::start(sa_cfg).value();

        // Stop Node B cleanly for planned failback, let Node A catch up 100% of Node B's delta!
        eng_b.request_stop();
        b_thread.join();
        const auto snap_b = eng_b.snapshot("venue").value();
        seq_in_after_b = snap_b.next_inbound_seq;
        seq_out_after_b = snap_b.next_outbound_seq;
        CHECK(seq_in_after_b > seq_in_after_a);
        CHECK(seq_out_after_b > seq_out_after_a);

        CHECK(primary_b.wait_replicated_outbound(1, seq_out_after_b - 1, 5000).ok());
        CHECK(primary_b.wait_replicated_inbound(1, seq_in_after_b - 1, 5000).ok());
        CHECK(primary_b.wait_caught_up(5000).ok());
        primary_b.stop();
    }

    // ------------------------------------------------------------------------
    // Stage 3: Promote recovered Node A back to Primary (Failback Complete!).
    // ------------------------------------------------------------------------
    auto promo_a = standby_a.promote();
    CHECK(promo_a.ok());
    CHECK(promo_a.value().next_inbound_seq == seq_in_after_b);
    CHECK(promo_a.value().next_outbound_seq == seq_out_after_b);

    {
        std::atomic<std::uint64_t> a2_active{0};
        std::atomic<std::uint64_t> a2_execs{0};
        nf::EngineConfig a2cfg{};
        a2cfg.storage.directory = dir_a;
        auto eng_a2 = nf::Engine<nf::FlatSchema, nf::Inline>::create(a2cfg).value();
        CHECK(eng_a2.on_session_active([&](nf::SessionContext&) {
            a2_active.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());
        CHECK(eng_a2.on_message([&](nf::SessionContext&, const nf::FlatMessageView& msg) {
            const auto mt = msg.find_unique(nf::tag::msg_type);
            if (mt.ok() && mt.value().value == "8") a2_execs.fetch_add(1, std::memory_order_relaxed);
            return nf::Status::success();
        }).ok());
        auto h_a2 = eng_a2.add_initiator({.name = "venue", .sender_comp_id = "TRADER",
                                          .target_comp_id = "VENUE", .endpoint = venue_ep}).value();
        std::thread a2_thread([&] { (void)eng_a2.run(); });

        CHECK(wait_until([&] { return a2_active.load() >= 1; }, 5000ms));
        auto sender_a2 = h_a2.sender();
        CHECK(send_order(sender_a2, "ORD-A-BACK1", "TSLA"));
        CHECK(send_order(sender_a2, "ORD-A-BACK2", "AMD"));
        CHECK(wait_until([&] { return a2_execs.load() == 2; }, 5000ms));

        eng_a2.request_stop();
        a2_thread.join();
    }

    CHECK(venue_orders.load() == 8);

    // Verify Node A's final journal has unbroken ResendRequest outbound history containing
    // orders from Stage 1 (A), Stage 2 (B), AND Stage 3 (A failback)!
    {
        const std::string ja_str = jpath_a.string();
        nf::JournalConfig jcfg{};
        jcfg.path = ja_str;
        jcfg.session_key = key;
        auto ja = nf::Journal::open(jcfg).value();
        bool saw_a1 = false, saw_b2 = false, saw_aback2 = false;
        for (std::uint64_t seq = 1; seq < ja.next_outbound_seq(); ++seq) {
            const auto* rec = ja.find_outbound(seq);
            CHECK(rec != nullptr);
            if (rec == nullptr) continue;
            if (rec->payload.find("ORD-A1") != std::string_view::npos) saw_a1 = true;
            if (rec->payload.find("ORD-B2") != std::string_view::npos) saw_b2 = true;
            if (rec->payload.find("ORD-A-BACK2") != std::string_view::npos) saw_aback2 = true;
        }
        CHECK(saw_a1 && saw_b2 && saw_aback2);
    }

    venue.request_stop();
    venue_thread.join();
}

// Test 4 (R3): Long-running bounded-capacity retention mirroring (total volume >> journal capacity).
void test_bounded_retention_sync() {
    TempDir tmp("ret");
    const std::string key = ha::session_key(nf::FixVersion::fix44, "RET_P", "VENUE");
    const auto p_path = tmp.path / "primary" / "session.nfxj";
    const auto s_path = tmp.path / "standby" / "session.nfxj";
    const std::string p_str = p_path.string();

    nf::JournalConfig pcfg{};
    pcfg.path = p_str;
    pcfg.session_key = key;
    pcfg.capacity_bytes = 8U * 8192U; // 64 KiB bounded total capacity
    pcfg.segment_bytes = 8192U;
    pcfg.max_records = 1024;
    auto p_journal = nf::Journal::open(pcfg).value();

    ha::PrimaryReplicationConfig prcfg{};
    prcfg.journal_path = p_path;
    prcfg.session_key = key;
    prcfg.bind_host = "127.0.0.1";
    prcfg.bind_port = 0;
    auto primary = ha::JournalReplicationPrimary::start(prcfg).value();

    ha::StandbyReplicationConfig srcfg{};
    srcfg.journal_path = s_path;
    srcfg.session_key = key;
    srcfg.primary_endpoint = primary.bound_endpoint();
    srcfg.capacity_bytes = pcfg.capacity_bytes;
    srcfg.segment_bytes = pcfg.segment_bytes;
    srcfg.max_records = pcfg.max_records;
    auto standby = ha::JournalReplicationStandby::start(srcfg).value();

    const std::string payload(1024, 'X');
    for (std::uint64_t seq = 1; seq <= 120; ++seq) {
        auto rec = p_journal.append(nf::RecordKind::outbound, seq, seq, 0, payload);
        CHECK(rec.ok());
        CHECK(primary.wait_replicated_record(rec.value().id, 3000).ok());
        CHECK(p_journal.set_retention_floor(seq > 4 ? seq - 4 : 1, 0).ok());
        if (p_journal.needs_maintenance()) CHECK(p_journal.poll_maintenance().ok());
    }
    CHECK(primary.wait_caught_up(3000).ok());
    const auto ss = standby.status();
    CHECK(ss.next_outbound_seq == 121);
    CHECK(ss.lowest_retained_outbound_seq >= 110);

    auto promo = standby.promote();
    CHECK(promo.ok() && promo.value().next_outbound_seq == 121);
    primary.stop();
}

// Test 5 (R4 + R5): wait_caught_up() fresh-scan barrier even with large poll_interval_ms +
// promote() pre_promote_fence abort & success contract.
void test_barrier_and_fence_contract() {
    TempDir tmp("barrier");
    const std::string key = ha::session_key(nf::FixVersion::fix44, "BAR_P", "VENUE");
    const auto p_path = tmp.path / "primary" / "session.nfxj";
    const auto s_path = tmp.path / "standby" / "session.nfxj";
    const std::string p_str = p_path.string();

    nf::JournalConfig pcfg{};
    pcfg.path = p_str;
    pcfg.session_key = key;
    auto p_journal = nf::Journal::open(pcfg).value();
    auto r1 = p_journal.append(nf::RecordKind::outbound, 1, 1, 0, make_dummy_frame("B", 1));
    CHECK(r1.ok());

    ha::PrimaryReplicationConfig prcfg{};
    prcfg.journal_path = p_path;
    prcfg.session_key = key;
    prcfg.bind_host = "127.0.0.1";
    prcfg.poll_interval_ms = 5000; // Deliberately slow idle poll interval!
    auto primary = ha::JournalReplicationPrimary::start(prcfg).value();

    ha::StandbyReplicationConfig srcfg{};
    srcfg.journal_path = s_path;
    srcfg.session_key = key;
    srcfg.primary_endpoint = primary.bound_endpoint();
    auto standby = ha::JournalReplicationStandby::start(srcfg).value();

    CHECK(primary.wait_replicated_record(r1.value().id, 5000).ok());
    CHECK(primary.wait_caught_up(5000).ok());

    // Append r2 while background thread is asleep in its 2000ms poll!
    auto r2 = p_journal.append(nf::RecordKind::outbound, 2, 2, 0, make_dummy_frame("B", 2));
    CHECK(r2.ok());
    // wait_caught_up(0) must NOT falsely succeed on stale pre-r2 head!
    const auto zero_wait = primary.wait_caught_up(0);
    CHECK(!zero_wait.ok() && zero_wait.code == nf::ErrorCode::write_stalled);

    // wait_caught_up(5000) must wake immediately via eventfd (< 4000ms, well below 5000ms poll) and replicate r2!
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(primary.wait_caught_up(5000).ok());
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    CHECK(elapsed_ms < 4000);
    CHECK(standby.status().next_outbound_seq == 3);

    // R4: Failing pre_promote_fence must abort promotion WITHOUT stopping Standby!
    const auto denied = standby.promote([]() -> nf::Status {
        return nf::Status{nf::ErrorCode::access_denied};
    });
    CHECK(!denied.ok() && denied.status().code == nf::ErrorCode::access_denied);
    CHECK(standby.status().running && !standby.status().promoted);

    // Standby is still live and replicates r3 after aborted promotion!
    auto r3 = p_journal.append(nf::RecordKind::outbound, 3, 3, 0, make_dummy_frame("B", 3));
    CHECK(r3.ok());
    CHECK(primary.wait_caught_up(3000).ok());
    CHECK(standby.status().next_outbound_seq == 4);

    // Passing fence succeeds and promotes cleanly.
    auto promoted = standby.promote([]() -> nf::Status { return nf::Status::success(); });
    CHECK(promoted.ok() && promoted.value().next_outbound_seq == 4);
    primary.stop();
}

// ---------------------------------------------------------------------------
// 6. R5 (2026-12-03 review): Primary inbound_id_to_seq map stays bounded over
//    a single persistent connection and single epoch across many rotations.
// ---------------------------------------------------------------------------
void test_primary_dependency_map_bounded() {
    TempDir dir("pmap");
    const std::string key = ha::session_key(nf::FixVersion::fix44, "PMAP", "PEER");
    const auto p_path = dir.path / "primary" / "session.nfxj";
    const auto s_path = dir.path / "standby" / "session.nfxj";
    const std::string p_str = p_path.string();

    nf::JournalConfig jcfg{};
    jcfg.path = p_str;
    jcfg.session_key = key;
    jcfg.capacity_bytes = 64 * 1024;
    jcfg.segment_bytes = 8 * 1024;
    jcfg.max_records = 4096;
    auto p_journal = nf::Journal::open(jcfg).value();

    ha::PrimaryReplicationConfig prcfg{};
    prcfg.journal_path = p_path;
    prcfg.session_key = key;
    prcfg.bind_host = "127.0.0.1";
    prcfg.poll_interval_ms = 1;
    auto primary = ha::JournalReplicationPrimary::start(prcfg).value();

    ha::StandbyReplicationConfig srcfg{};
    srcfg.journal_path = s_path;
    srcfg.session_key = key;
    srcfg.primary_endpoint = primary.bound_endpoint();
    srcfg.capacity_bytes = jcfg.capacity_bytes;
    srcfg.segment_bytes = jcfg.segment_bytes;
    srcfg.max_records = jcfg.max_records;
    auto standby = ha::JournalReplicationStandby::start(srcfg).value();
    CHECK(wait_until([&] { return standby.status().connected; }, std::chrono::milliseconds(3000)));

    // Stream 160 inbound + outbound(with dependency) + delivery cycles across many
    // 8 KiB segment rotations on a single persistent connection and single epoch.
    std::uint64_t in_seq = 1;
    std::uint64_t out_seq = 1;
    for (int i = 0; i < 160; ++i) {
        auto in_r = p_journal.append(nf::RecordKind::inbound, in_seq, 0, 0, make_dummy_frame("IN-" + std::to_string(i), in_seq));
        CHECK(in_r.ok());
        if (!in_r.ok()) break;
        auto out_r = p_journal.append(nf::RecordKind::outbound, out_seq, out_seq, in_r.value().id,
                                      make_dummy_frame("OUT-" + std::to_string(i), out_seq));
        CHECK(out_r.ok());
        if (!out_r.ok()) break;
        auto del_r = p_journal.append(nf::RecordKind::delivery, in_seq, 0, in_r.value().id, {});
        CHECK(del_r.ok());
        if (!del_r.ok()) break;
        ++in_seq;
        ++out_seq;

        const std::uint64_t out_floor = out_seq > 8 ? out_seq - 8 : 1;
        CHECK(primary.wait_replicated_record(del_r.value().id, 3000).ok());
        CHECK(p_journal.set_retention_floor(out_floor, in_r.value().id).ok());
        if (p_journal.needs_maintenance()) {
            CHECK(p_journal.poll_maintenance().ok());
        }
    }
    CHECK(p_journal.flush_maintenance().ok());
    CHECK(primary.wait_caught_up(5000).ok());
    {
        const auto pst = primary.status();
        CHECK(pst.acked_inbound_seq == in_seq - 1);
        CHECK(pst.tracked_inbound_dependencies == 0);
    }

    // Verify in-flight (undelivered) inbound dependency is still tracked until its delivery arrives.
    auto pending_in = p_journal.append(nf::RecordKind::inbound, in_seq, 0, 0, make_dummy_frame("PEND", in_seq));
    CHECK(pending_in.ok());
    CHECK(primary.wait_replicated_record(pending_in.value().id, 3000).ok());
    CHECK(primary.status().tracked_inbound_dependencies == 1);
    auto pending_out = p_journal.append(nf::RecordKind::outbound, out_seq, out_seq, pending_in.value().id,
                                        make_dummy_frame("PEND-OUT", out_seq));
    CHECK(pending_out.ok());
    auto pending_del = p_journal.append(nf::RecordKind::delivery, in_seq, 0, pending_in.value().id, {});
    CHECK(pending_del.ok());
    CHECK(primary.wait_caught_up(5000).ok());
    CHECK(primary.status().tracked_inbound_dependencies == 0);
    CHECK(standby.status().next_inbound_seq == in_seq + 1);
    CHECK(standby.status().next_outbound_seq == out_seq + 1);

    standby.stop();
    primary.stop();
}

// ---------------------------------------------------------------------------
// 7. F1 (2026-12-03 follow-up review): Primary completed checkpoint published
//    BEFORE Standby catches up MUST NOT drop reply dependencies on Standby.
// ---------------------------------------------------------------------------
void test_checkpoint_before_catchup_preserves_dependencies() {
    TempDir dir("ckp_catchup");
    const std::string key = ha::session_key(nf::FixVersion::fix44, "CKPDEP", "PEER");
    const auto p_path = dir.path / "primary" / "session.nfxj";
    const auto s_path = dir.path / "standby" / "session.nfxj";
    const std::string p_str = p_path.string();

    nf::JournalConfig jcfg{};
    jcfg.path = p_str;
    jcfg.session_key = key;
    jcfg.capacity_bytes = 64 * 1024;
    jcfg.segment_bytes = 8 * 1024;
    jcfg.max_records = 256;
    auto p_journal = nf::Journal::open(jcfg).value();

    // Write 10 complete inbound -> dependent outbound -> delivery cycles AND publish
    // a completed checkpoint BEFORE starting Primary/Standby replication.
    nf::RecordId last_in_id = 0;
    for (std::uint64_t seq = 1; seq <= 10; ++seq) {
        auto in_r = p_journal.append(nf::RecordKind::inbound, seq, 0, 0, make_dummy_frame("IN", seq));
        CHECK(in_r.ok());
        auto out_r = p_journal.append(nf::RecordKind::outbound, seq, seq, in_r.value().id,
                                      make_dummy_frame("OUT", seq));
        CHECK(out_r.ok());
        auto del_r = p_journal.append(nf::RecordKind::delivery, seq, 0, in_r.value().id, {});
        CHECK(del_r.ok());
        last_in_id = in_r.value().id;
    }
    CHECK(p_journal.publish_checkpoint(last_in_id, 1).ok());

    // Also add an 11th in-flight cycle where outbound is written with dependency
    // BEFORE delivery arrives (simulating failover mid-delivery).
    auto in11 = p_journal.append(nf::RecordKind::inbound, 11, 0, 0, make_dummy_frame("IN11", 11));
    CHECK(in11.ok());
    auto out11 = p_journal.append(nf::RecordKind::outbound, 11, 11, in11.value().id,
                                  make_dummy_frame("OUT11", 11));
    CHECK(out11.ok());

    ha::PrimaryReplicationConfig prcfg{};
    prcfg.journal_path = p_path;
    prcfg.session_key = key;
    prcfg.bind_host = "127.0.0.1";
    prcfg.poll_interval_ms = 1;
    auto primary = ha::JournalReplicationPrimary::start(prcfg).value();

    ha::StandbyReplicationConfig srcfg{};
    srcfg.journal_path = s_path;
    srcfg.session_key = key;
    srcfg.primary_endpoint = primary.bound_endpoint();
    srcfg.capacity_bytes = jcfg.capacity_bytes;
    srcfg.segment_bytes = jcfg.segment_bytes;
    srcfg.max_records = jcfg.max_records;
    auto standby = ha::JournalReplicationStandby::start(srcfg).value();

    CHECK(primary.wait_caught_up(5000).ok());
    // In-flight seq 11 has no delivery yet -> exactly 1 tracked dependency; seq 1..10 pruned on delivery.
    CHECK(primary.status().tracked_inbound_dependencies == 1);

    CHECK(standby.promote().ok());
    primary.stop();

    // Open Standby's promoted journal and verify EVERY outbound record (1..11)
    // has its dependency pointing to the exact matching Standby inbound RecordId.
    const std::string s_str = s_path.string();
    nf::JournalConfig sjcfg = jcfg;
    sjcfg.path = s_str;
    auto s_journal = nf::Journal::open(sjcfg).value();
    std::map<std::uint64_t, nf::RecordId> standby_in_ids;
    for (const auto& rec : s_journal.records()) {
        if (rec.kind == nf::RecordKind::inbound) {
            standby_in_ids[rec.seq] = rec.id;
        }
    }
    CHECK(standby_in_ids.size() == 11);
    for (std::uint64_t seq = 1; seq <= 11; ++seq) {
        const auto* out = s_journal.find_outbound(seq);
        CHECK(out != nullptr);
        CHECK(out != nullptr && out->dependency != 0 && out->dependency == standby_in_ids[seq]);
    }
}

} // namespace

int main() {
    test_async_rotation_epoch_and_reconnect();
    test_sync_ack_and_identity_validation();
    test_live_fix_failover_and_symmetric_failback();
    test_bounded_retention_sync();
    test_barrier_and_fence_contract();
    test_primary_dependency_map_bounded();
    test_checkpoint_before_catchup_preserves_dependencies();

    if (g_failures != 0) {
        std::cerr << "HA replication tests failed with " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "HA Primary-Standby .nfxj journal replication (async, sync-ack, rotation, epoch, failover & symmetric failback) passed\n";
    return 0;
}
