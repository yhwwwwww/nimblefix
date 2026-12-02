#include "test_process_utils.hpp"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace tu = nimblefix::test_util;

namespace {

int g_failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #cond << '\n'; ++g_failures; } \
} while (false)

tu::CommandResult exec_cli(const std::filesystem::path& bin, const std::filesystem::path& cwd,
                           const std::vector<std::string>& args, int expected = 0,
                           const std::map<std::string, std::string>& env = {}) {
    std::vector<std::string> argv{bin.string()};
    argv.insert(argv.end(), args.begin(), args.end());
    auto res = tu::run_command(argv, cwd, env, {}, false, 20'000);
    if (res.exit_code != expected) {
        std::cerr << "CLI failed: exit=" << res.exit_code << " expected=" << expected
                  << "\nstdout=" << res.stdout_text << "\nstderr=" << res.stderr_text << '\n';
        ++g_failures;
    }
    return res;
}

std::string replace_first(std::string s, std::string_view from, std::string_view to) {
    const auto pos = s.find(from);
    if (pos != std::string::npos) s.replace(pos, from.size(), to);
    return s;
}

std::string json_quote(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path binary;
    std::filesystem::path root_repo = std::filesystem::current_path();
    for (int i = 1; i < argc; ++i) {
        const std::string_view a{argv[i]};
        if (a == "--binary" && i + 1 < argc) binary = std::filesystem::absolute(argv[++i]);
        else if (a == "--root" && i + 1 < argc) root_repo = std::filesystem::absolute(argv[++i]);
    }
    if (binary.empty()) {
        std::cerr << "usage: cli-test --binary PATH [--root DIR]\n";
        return 2;
    }

    try {
        tu::TempDir tmp("nimblefix-cli-");
        const auto root = tmp.path;
        (void)exec_cli(binary, root, {"--help"});
        CHECK(exec_cli(binary, root, {"--version"}).stdout_text.find("0.4.0") != std::string::npos);

        const auto doctor = exec_cli(binary, root, {"doctor", "--json"}).stdout_text;
        CHECK(tu::json_string_field(doctor, "confirmation") == "appended");
        CHECK(doctor.find("\"queued\"") != std::string::npos);
        const bool has_fix44 = tu::json_bool_field(doctor, "fix44").value_or(false);
        const bool has_xml = tu::json_bool_field(doctor, "xml").value_or(false);

        const auto config_dir = root / "配置 with spaces";
        const auto created = exec_cli(binary, root, {"init", "--directory", config_dir.string(), "--json"}).stdout_text;
        const auto acc_path_str = tu::json_string_field(created, "acceptor");
        CHECK(acc_path_str.has_value() && std::filesystem::is_regular_file(*acc_path_str));
        const std::string original = tu::read_file_bytes(config_dir / "acceptor.toml");
        (void)exec_cli(binary, root, {"init", "--directory", config_dir.string()}, 2);
        CHECK(tu::read_file_bytes(config_dir / "acceptor.toml") == original);
        CHECK(tu::json_bool_field(
            exec_cli(binary, root, {"validate", "--config", (config_dir / "acceptor.toml").string(), "--json"}).stdout_text,
            "valid").value_or(false));
        CHECK(!std::filesystem::exists(config_dir / "state"));

        // Failover + ShardedEngine TOML validation
        const auto failover_toml = config_dir / "failover_initiator.toml";
        tu::write_file_bytes(failover_toml,
            "version = 1\n"
            "[engine]\n"
            "dispatch = \"inline\"\n"
            "io_backend = \"epoll\"\n"
            "idle_strategy = \"hybrid_backoff\"\n"
            "idle_spin_iterations = 5000\n"
            "idle_yield_iterations = 500\n"
            "shards = 4\n"
            "cpu_cores = [0, 1, 2, 3]\n"
            "[engine.storage]\n"
            "directory = \"state-failover\"\n"
            "[[sessions]]\n"
            "name = \"venue\"\n"
            "role = \"initiator\"\n"
            "sender_comp_id = \"BUY\"\n"
            "target_comp_id = \"SELL\"\n"
            "allow_sequence_reset = true\n"
            "endpoints = [\"127.0.0.1:19876\", \"127.0.0.1:19877\"]\n"
            "[sessions.connection_strategy]\n"
            "policy = \"ordered\"\n"
            "initial_backoff_ms = 100\n"
            "max_backoff_ms = 5000\n"
            "backoff_multiplier = 2\n"
            "max_retries = 10\n"
            "reset_to_primary_on_success = true\n"
            "immediate_failover = true\n"
            "[sessions.socket_options]\n"
            "local_bind_ip = \"127.0.0.1\"\n"
            "local_bind_port = 0\n"
            "tcp_quickack = true\n"
            "so_busy_poll_us = 50\n"
            "send_buffer_bytes = 65536\n"
            "recv_buffer_bytes = 65536\n"
            "[sessions.schedule]\n"
            "enabled = true\n"
            "weekdays = [1, 2, 3, 4, 5]\n"
            "start_utc = \"00:00:00\"\n"
            "end_utc = \"24:00:00\"\n"
            "reset_on_schedule_boundary = true\n");
        CHECK(tu::json_bool_field(
            exec_cli(binary, root, {"validate", "--config", failover_toml.string(), "--json"}).stdout_text,
            "valid").value_or(false));

        // Reject invalid local_bind_ip and acceptor-level socket_options
        const auto bad_sock_toml = config_dir / "bad_sock.toml";
        tu::write_file_bytes(bad_sock_toml,
            "version = 1\n[engine.storage]\ndirectory = \"state-bs\"\n"
            "[[sessions]]\nname = \"v\"\nrole = \"initiator\"\nsender_comp_id = \"B\"\n"
            "target_comp_id = \"S\"\nendpoint = \"127.0.0.1:19876\"\n"
            "[sessions.socket_options]\nlocal_bind_ip = \"not-an-ip\"\n");
        const auto bad_sock_res = exec_cli(binary, root, {"validate", "--config", bad_sock_toml.string(), "--json"}, 2);
        CHECK(bad_sock_res.stderr_text.find("local_bind_ip") != std::string::npos);

        if (has_fix44) {
            const auto typed = config_dir / "typed.toml";
            const std::string typed_content = replace_first(original, "schema = \"none\"", "schema = \"fix44\"");
            tu::write_file_bytes(typed, typed_content);
            (void)exec_cli(binary, root, {"validate", "--config", typed.string(), "--json"});
            tu::write_file_bytes(typed, replace_first(typed_content, "transport = \"FIX.4.4\"", "transport = \"FIX.4.2\""));
            const auto mismatch = exec_cli(binary, root, {"validate", "--config", typed.string(), "--json"}, 2);
            CHECK(mismatch.stderr_text.find("dictionary version") != std::string::npos);
            if (has_xml) {
                const auto dicts = root_repo / "schemas" / "standard";
                tu::write_file_bytes(typed, replace_first(typed_content, "[engine.storage]",
                    "dictionary = " + json_quote((dicts / "FIX44.xml").string()) + "\n[engine.storage]"));
                (void)exec_cli(binary, root, {"validate", "--config", typed.string(), "--json"});
                tu::write_file_bytes(typed, replace_first(typed_content, "[engine.storage]",
                    "dictionary = " + json_quote((dicts / "FIX42.xml").string()) + "\n[engine.storage]"));
                const auto fp_err = exec_cli(binary, root, {"validate", "--config", typed.string(), "--json"}, 2);
                CHECK(fp_err.stderr_text.find("fingerprint") != std::string::npos);
            }
        }

        (void)exec_cli(binary, root, {"run", "--config", (config_dir / "acceptor.toml").string(), "--duration-ms", "1x"}, 2);
        (void)exec_cli(binary, root, {"unknown-command"}, 2);

        const auto bad = config_dir / "bad.toml";
        tu::write_file_bytes(bad,
            "version = 2\n[engine]\ndispatch = \"mistyped\"\nunknown_key = true\n"
            "[engine.storage]\ndirectory = \"state\"\nconfirmation = \"synced\"\n"
            "[[sessions]]\nname = \"bad\"\nrole = \"initiator\"\nsender_comp_id = \"BUY\"\n"
            "target_comp_id = \"SELL\"\nendpoint = \"127.0.0.1:65537\"\n"
            "[sessions.logon]\npassword = \"SHOULD-NEVER-APPEAR\"\n");
        const auto bad_res = exec_cli(binary, root, {"validate", "--config", bad.string(), "--json"}, 2);
        CHECK(bad_res.stderr_text.find("\"field\"") != std::string::npos);
        CHECK((bad_res.stdout_text + bad_res.stderr_text).find("SHOULD-NEVER-APPEAR") == std::string::npos);

        // inspect frame credential redaction
        const std::string secret = "CLI-SECRET-DO-NOT-JOURNAL";
        const auto raw_path = root / "logon.fix";
        tu::write_file_bytes(raw_path, tu::make_fix_wire("FIX.4.4", 1, "A", "BUY", "SELL",
            {{98, "0"}, {108, "30"}, {553, "demo"}, {554, secret}}));
        const auto insp = exec_cli(binary, root, {"inspect", "frame", "--path", raw_path.string(), "--json"});
        CHECK((insp.stdout_text + insp.stderr_text).find(secret) == std::string::npos);
        CHECK(insp.stdout_text.find("\"tag\":554,\"value\":\"<redacted>\"") != std::string::npos);

        // Live server run + auth + sub-ms timestamp + telemetry + replay
        const auto config = config_dir / "acceptor.toml";
        const auto telemetry_file = config_dir / "telemetry.nfxt";
        std::string content = replace_first(original, "127.0.0.1:9876", "127.0.0.1:0");
        content = replace_first(content, "[engine.storage]",
            "telemetry_path = " + json_quote(telemetry_file.string()) + "\ntelemetry_stage_probes = true\n[engine.storage]");
        content += "\ntimestamp_precision = \"us\"\nverify_checksum = true\n"
                   "[sessions.authentication]\nmethod = \"credentials\"\nusername = \"demo\"\n"
                   "password_env = \"NIMBLEFIX_CLI_TEST_PASSWORD\"\nrequire_tls = false\n";
        tu::write_file_bytes(config, content);
        const std::map<std::string, std::string> env{{"NIMBLEFIX_CLI_TEST_PASSWORD", secret}};
        (void)exec_cli(binary, root, {"validate", "--config", config.string(), "--json"}, 0, env);

        auto server = tu::ChildProcess::spawn({binary.string(), "run", "--config", config.string(), "--json"}, root, env);
        std::uint16_t port = 0;
        for (;;) {
            const auto line = server.read_stdout_line(10'000);
            CHECK(line.has_value());
            if (!line) break;
            if (tu::json_string_field(*line, "event") == "listening") {
                port = static_cast<std::uint16_t>(tu::json_int_field(*line, "port").value_or(0));
                break;
            }
        }
        CHECK(port > 0);

        // Bad credentials rejected before opening journal
        {
            auto rej = tu::RawTcpSocket::connect_loopback(port);
            rej.send_all(tu::make_fix_wire("FIX.4.4", 1, "A", "BUY", "SELL",
                {{98, "0"}, {108, "30"}, {553, "demo"}, {554, "wrong"}}));
            CHECK(rej.recv_some(1024, 3'000).empty());
        }
        bool any_nfxj_before = false;
        if (std::filesystem::exists(config_dir / "state")) {
            for (const auto& e : std::filesystem::recursive_directory_iterator(config_dir / "state")) {
                if (e.path().extension() == ".nfxj") any_nfxj_before = true;
            }
        }
        CHECK(!any_nfxj_before);

        // Valid credentials + business order + SIGTERM clean logout
        {
            auto peer = tu::RawTcpSocket::connect_loopback(port);
            peer.send_all(tu::read_file_bytes(raw_path));
            auto lreply = peer.read_fix_frame(5'000);
            CHECK(lreply.has_value() && (*lreply)["35"] == "A");
            CHECK((*lreply)["52"].size() == 24); // microsecond SendingTime

            peer.send_all(tu::make_fix_wire("FIX.4.4", 2, "D", "BUY", "SELL",
                {{11, "CLI-ORDER"}, {55, "AAPL"}, {54, "1"}, {38, "100"}, {40, "1"}}));
            bool saw_msg = false;
            for (int tries = 0; tries < 10; ++tries) {
                const auto line = server.read_stdout_line(5'000);
                if (!line) break;
                if (tu::json_string_field(*line, "event") == "message") {
                    CHECK(tu::json_int_field(*line, "business_messages").value_or(0) == 1);
                    saw_msg = true;
                    break;
                }
            }
            CHECK(saw_msg);

            server.send_signal(SIGTERM);
            auto lo = peer.read_fix_frame(5'000);
            CHECK(lo.has_value() && (*lo)["35"] == "5");
            peer.send_all(tu::make_fix_wire("FIX.4.4", 3, "5", "BUY", "SELL"));
        }

        const auto done = server.wait_exit(10'000);
        CHECK(done.exit_code == 128 + SIGTERM);
        CHECK((done.stdout_text + done.stderr_text).find(secret) == std::string::npos);
        CHECK(done.stdout_text.find("\"event\":\"stopped\"") != std::string::npos);

        // Check no secret leaked to disk + find session.nfxj
        std::vector<std::filesystem::path> journals;
        std::size_t state_files = 0;
        for (const auto& e : std::filesystem::recursive_directory_iterator(config_dir / "state")) {
            if (!e.is_regular_file()) continue;
            ++state_files;
            CHECK(tu::read_file_bytes(e.path()).find(secret) == std::string::npos);
            if (e.path().filename() == "session.nfxj") journals.push_back(e.path());
        }
        CHECK(state_files > 0 && journals.size() == 1);

        // Telemetry CLI --json & --prometheus
        CHECK(std::filesystem::is_regular_file(telemetry_file));
        const auto tel_json = exec_cli(binary, root, {"telemetry", "--path", telemetry_file.string(), "--json"}).stdout_text;
        CHECK(tu::json_int_field(tel_json, "pid").value_or(0) > 0);
        CHECK(tu::json_int_field(tel_json, "business_deliveries").value_or(0) == 1);
        CHECK(tel_json.find("\"parse\":{\"count\":") != std::string::npos);
        const auto tel_prom = exec_cli(binary, root, {"telemetry", "--path", telemetry_file.string(), "--prometheus"}).stdout_text;
        CHECK(tel_prom.find("nimblefix_session_business_deliveries_total") != std::string::npos);
        CHECK(tel_prom.find("stage=\"parse\",quantile=\"0.99\"") != std::string::npos);

        // Replay CLI offline & TCP
        const auto rep_off = exec_cli(binary, root, {
            "replay", "--path", journals[0].string(),
            "--direction", "inbound", "--skip-admin", "--json"}).stdout_text;
        CHECK(tu::json_string_field(rep_off, "mode") == "offline");
        CHECK(tu::json_int_field(rep_off, "replayed_frames").value_or(0) == 1);
        CHECK(tu::json_int_field(rep_off, "invalid_frames").value_or(1) == 0);

        auto [sink_srv, sink_port] = tu::RawTcpSocket::listen_loopback();
        auto rep_proc = tu::ChildProcess::spawn({
            binary.string(), "replay", "--path", journals[0].string(),
            "--direction", "inbound", "--skip-admin",
            "--endpoint", "127.0.0.1:" + std::to_string(sink_port), "--json"}, root);
        auto conn = sink_srv.accept(5'000);
        std::string replayed_wire;
        for (;;) {
            const std::string chunk = conn.recv_some(4096, 5'000);
            if (chunk.empty()) break;
            replayed_wire += chunk;
        }
        const auto rep_done = rep_proc.wait_exit(10'000);
        CHECK(rep_done.ok());
        CHECK(tu::json_string_field(rep_done.stdout_text, "mode") == "tcp");
        CHECK(tu::json_int_field(rep_done.stdout_text, "replayed_frames").value_or(0) == 1);
        CHECK(replayed_wire.find("11=CLI-ORDER\x01") != std::string::npos);
        CHECK(replayed_wire.find("35=D\x01") != std::string::npos);

        // Live ShardedEngine (shards = 2) + per-session heterogeneous schemas (fix42 & fix50sp2)
        // + unexpected_field_policy = "ignore_with_metric" + telemetry unexpected_fields + replay --schema/--xml
        if (has_fix44) {
            const auto sharded_cfg = config_dir / "sharded_hetero.toml";
            const auto sharded_tel = config_dir / "sharded_telemetry.nfxt";
            tu::write_file_bytes(sharded_cfg,
                "version = 1\n"
                "[engine]\n"
                "dispatch = \"queued\"\n"
                "shards = 2\n"
                "telemetry_path = " + json_quote(sharded_tel.string()) + "\n"
                "[engine.storage]\n"
                "directory = \"state-sharded\"\n"
                "[[listeners]]\n"
                "name = \"shared\"\n"
                "endpoint = \"127.0.0.1:0\"\n"
                "[listeners.socket_options]\n"
                "tcp_quickack = true\n"
                "recv_buffer_bytes = 65536\n"
                "[[sessions]]\n"
                "name = \"acc-42\"\n"
                "role = \"acceptor\"\n"
                "listener = \"shared\"\n"
                "transport = \"FIX.4.2\"\n"
                "schema = \"fix42\"\n"
                "unexpected_field_policy = \"ignore_with_metric\"\n"
                "check_sending_time = false\n"
                "local_comp_id = \"S42\"\n"
                "remote_comp_id = \"C42\"\n"
                "[[sessions]]\n"
                "name = \"acc-50\"\n"
                "role = \"acceptor\"\n"
                "listener = \"shared\"\n"
                "transport = \"FIXT.1.1\"\n"
                "default_appl_ver_id = \"9\"\n"
                "schema = \"fix50sp2\"\n"
                "check_sending_time = false\n"
                "local_comp_id = \"S50\"\n"
                "remote_comp_id = \"C50\"\n");
            (void)exec_cli(binary, root, {"validate", "--config", sharded_cfg.string(), "--json"});
            CHECK(!std::filesystem::exists(sharded_tel));

            auto sh_srv = tu::ChildProcess::spawn({binary.string(), "run", "--config", sharded_cfg.string(), "--json"}, root);
            std::uint16_t sh_port = 0;
            for (;;) {
                const auto line = sh_srv.read_stdout_line(10'000);
                CHECK(line.has_value());
                if (!line) break;
                if (tu::json_string_field(*line, "event") == "listening") {
                    sh_port = static_cast<std::uint16_t>(tu::json_int_field(*line, "port").value_or(0));
                    break;
                }
            }
            CHECK(sh_port > 0);

            {
                auto p42 = tu::RawTcpSocket::connect_loopback(sh_port);
                p42.send_all(tu::make_fix_wire("FIX.4.2", 1, "A", "C42", "S42", {{98, "0"}, {108, "30"}}));
                auto r42 = p42.read_fix_frame(5'000);
                CHECK(r42.has_value() && (*r42)["35"] == "A");

                auto p50 = tu::RawTcpSocket::connect_loopback(sh_port);
                p50.send_all(tu::make_fix_wire("FIXT.1.1", 1, "A", "C50", "S50", {{98, "0"}, {108, "30"}, {1137, "9"}}));
                auto r50 = p50.read_fix_frame(5'000);
                CHECK(r50.has_value() && (*r50)["35"] == "A" && (*r50)["1137"] == "9");

                // Send FIX 4.2 NewOrderSingle WITH unknown custom field 9999=EXT (counted by ignore_with_metric!)
                p42.send_all(tu::make_fix_wire("FIX.4.2", 2, "D", "C42", "S42",
                    {{11, "O42"}, {21, "1"}, {55, "IBM"}, {54, "1"},
                     {60, "20261127-12:00:00"}, {38, "10"}, {40, "1"}, {9999, "EXT"}}));
                // Send FIXT.1.1 + FIX50SP2 NewOrderSingle (routed to Shard 1!)
                p50.send_all(tu::make_fix_wire("FIXT.1.1", 2, "D", "C50", "S50",
                    {{1128, "9"}, {11, "O50"}, {55, "NVDA"}, {54, "1"},
                     {60, "20261127-12:00:00.000"}, {38, "20"}, {40, "1"}}));

                bool saw_both = false;
                for (int tries = 0; tries < 30; ++tries) {
                    const auto line = sh_srv.read_stdout_line(5'000);
                    if (!line) break;
                    if (tu::json_string_field(*line, "event") == "message" &&
                        tu::json_int_field(*line, "business_messages").value_or(0) == 2) {
                        saw_both = true;
                        break;
                    }
                }
                CHECK(saw_both);

                sh_srv.send_signal(SIGTERM);
                auto lo42 = p42.read_fix_frame(5'000);
                if (lo42 && (*lo42)["35"] == "5") p42.send_all(tu::make_fix_wire("FIX.4.2", 3, "5", "C42", "S42"));
                auto lo50 = p50.read_fix_frame(5'000);
                if (lo50 && (*lo50)["35"] == "5") p50.send_all(tu::make_fix_wire("FIXT.1.1", 3, "5", "C50", "S50"));
            }
            const auto sh_done = sh_srv.wait_exit(10'000);
            CHECK(sh_done.exit_code == 128 + SIGTERM);

            const auto sh_tel_json = exec_cli(binary, root, {"telemetry", "--path", sharded_tel.string(), "--json"}).stdout_text;
            CHECK(sh_tel_json.find("\"unexpected_fields\":1") != std::string::npos);
            const auto sh_tel_text = exec_cli(binary, root, {"telemetry", "--path", sharded_tel.string()}).stdout_text;
            CHECK(sh_tel_text.find("unexpected_fields=1") != std::string::npos);

            const auto rep_schema = exec_cli(binary, root, {
                "replay", "--path", journals[0].string(), "--schema", "fix44",
                "--direction", "inbound", "--skip-admin", "--json"}).stdout_text;
            CHECK(tu::json_int_field(rep_schema, "replayed_frames").value_or(0) == 1);
            if (has_xml) {
                const auto rep_xml = exec_cli(binary, root, {
                    "replay", "--path", journals[0].string(),
                    "--xml", (root_repo / "schemas" / "standard" / "FIX44.xml").string(),
                    "--direction", "inbound", "--skip-admin", "--json"}).stdout_text;
                CHECK(tu::json_int_field(rep_xml, "replayed_frames").value_or(0) == 1);
            }

            // --- Phase 5.2: Human-readable journal query & live tail ---
            {
                const auto q_human = exec_cli(binary, root, {
                    "query", "--path", journals[0].string(), "--schema", "fix44",
                    "--direction", "inbound", "--skip-admin",
                    "--where", "Side=BUY && OrderQty>=1"}).stdout_text;
                CHECK(q_human.find("NewOrderSingle(D)") != std::string::npos);
                CHECK(q_human.find("Side(54)=1(BUY)") != std::string::npos);

                const auto q_json = exec_cli(binary, root, {
                    "query", "--path", journals[0].string(), "--schema", "fix44",
                    "--direction", "inbound", "--skip-admin",
                    "--where", "has(ClOrdID) && !(Side=SELL)", "--json"}).stdout_text;
                CHECK(q_json.find("\"msg_name\":\"NewOrderSingle\"") != std::string::npos);
                CHECK(q_json.find("\"enum\":\"BUY\"") != std::string::npos);

                const auto q_none = exec_cli(binary, root, {
                    "query", "--path", journals[0].string(), "--schema", "fix44",
                    "--direction", "inbound", "--skip-admin",
                    "--where", "Side=SELL || OrderQty>999999"}).stdout_text;
                CHECK(q_none.empty());

                const auto tail_out = exec_cli(binary, root, {
                    "tail", "--path", journals[0].string(), "--schema", "fix44",
                    "--direction", "inbound", "--skip-admin",
                    "--poll-ms", "10", "--duration-ms", "150"}).stdout_text;
                CHECK(tail_out.find("NewOrderSingle(D)") != std::string::npos);
            }

            // --- Phase 5.2: Live local control socket (`run --control-socket` + `ctl`) ---
            {
                const auto write_cfg = [](const std::filesystem::path& p, const std::string& content) {
                    std::ofstream out(p, std::ios::binary | std::ios::trunc);
                    out << content;
                };
                const auto ctl_sock = root / "nimblefix.ctl.sock";
                const auto ctl_cfg = root / "ctl_live.toml";
                const auto ctl_store = root / "ctl_state";
                write_cfg(ctl_cfg,
                    "version = 1\n"
                    "[engine]\n"
                    "dispatch = \"inline\"\n"
                    "schema = \"none\"\n"
                    "[engine.storage]\n"
                    "directory = \"" + ctl_store.string() + "\"\n"
                    "confirmation = \"appended\"\n"
                    "[[listeners]]\n"
                    "name = \"main\"\n"
                    "endpoint = \"127.0.0.1:0\"\n"
                    "[[sessions]]\n"
                    "name = \"s1\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL1\"\n");

                auto ctl_srv = tu::ChildProcess::spawn({
                    binary.string(), "run", "--config", ctl_cfg.string(),
                    "--control-socket", ctl_sock.string(), "--json"}, root);

                std::uint16_t ctl_port = 0;
                bool saw_ctl_sock = false;
                for (int tries = 0; tries < 20 && (!saw_ctl_sock || ctl_port == 0); ++tries) {
                    const auto line = ctl_srv.read_stdout_line(5'000);
                    CHECK(line.has_value());
                    if (!line) break;
                    const auto ev = tu::json_string_field(*line, "event");
                    if (ev == "control_socket") saw_ctl_sock = true;
                    if (ev == "listening") {
                        ctl_port = static_cast<std::uint16_t>(tu::json_int_field(*line, "port").value_or(0));
                    }
                }
                CHECK(saw_ctl_sock && ctl_port > 0);

                // 1. status
                const auto st1 = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "status"}).stdout_text;
                CHECK(st1.find("\"ok\":true") != std::string::npos);
                CHECK(st1.find("\"name\":\"s1\"") != std::string::npos);
                CHECK(st1.find("\"deactivated\":false") != std::string::npos);

                // 2. deactivate & verify
                const auto deact = exec_cli(binary, root, {
                    "ctl", "--socket", ctl_sock.string(), "deactivate",
                    "--session", "s1", "--reason", "maintenance"}).stdout_text;
                CHECK(deact.find("\"ok\":true") != std::string::npos);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                const auto st2 = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "status"}).stdout_text;
                CHECK(st2.find("\"deactivated\":true") != std::string::npos);

                // 3. activate & verify
                const auto act = exec_cli(binary, root, {
                    "ctl", "--socket", ctl_sock.string(), "activate", "--session", "s1"}).stdout_text;
                CHECK(act.find("\"ok\":true") != std::string::npos);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                const auto st3 = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "status"}).stdout_text;
                CHECK(st3.find("\"deactivated\":false") != std::string::npos);

                // 4. live config reload: remove s1, add s2, then verify live Logon on s2!
                write_cfg(ctl_cfg,
                    "version = 1\n"
                    "[engine]\n"
                    "dispatch = \"inline\"\n"
                    "schema = \"none\"\n"
                    "[engine.storage]\n"
                    "directory = \"" + ctl_store.string() + "\"\n"
                    "confirmation = \"appended\"\n"
                    "[[listeners]]\n"
                    "name = \"main\"\n"
                    "endpoint = \"127.0.0.1:0\"\n"
                    "[[sessions]]\n"
                    "name = \"s2\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL2\"\n");
                const auto rel = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "reload"}).stdout_text;
                CHECK(rel.find("\"ok\":true") != std::string::npos);
                CHECK(rel.find("\"added\":[\"s2\"]") != std::string::npos);
                CHECK(rel.find("\"removed\":[\"s1\"]") != std::string::npos);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));

                {
                    auto c2 = tu::RawTcpSocket::connect_loopback(ctl_port);
                    c2.send_all(tu::make_fix_wire("FIX.4.4", 1, "A", "CL2", "GW", {{98, "0"}, {108, "30"}}));
                    auto r2 = c2.read_fix_frame(5'000);
                    CHECK(r2.has_value() && (*r2)["35"] == "A");
                }

                // 4b (R9): modifying an existing session's settings must report "updated", NOT "unchanged"!
                write_cfg(ctl_cfg,
                    "version = 1\n"
                    "[engine]\n"
                    "dispatch = \"inline\"\n"
                    "schema = \"none\"\n"
                    "[engine.storage]\n"
                    "directory = \"" + ctl_store.string() + "\"\n"
                    "confirmation = \"appended\"\n"
                    "[[listeners]]\n"
                    "name = \"main\"\n"
                    "endpoint = \"127.0.0.1:0\"\n"
                    "[[sessions]]\n"
                    "name = \"s2\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL2_UPDATED\"\n");
                const auto rel_upd = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "reload"}).stdout_text;
                CHECK(rel_upd.find("\"ok\":true") != std::string::npos);
                CHECK(rel_upd.find("\"updated\":[\"s2\"]") != std::string::npos);
                CHECK(rel_upd.find("\"unchanged\":0") != std::string::npos);

                // 4c (R9): changing engine/listener config (including queue limits, idle_spin, queued, backlog)
                // must return ok:false with requires_restart:true!
                write_cfg(ctl_cfg,
                    "version = 1\n"
                    "[engine]\n"
                    "dispatch = \"queued\"\n"
                    "schema = \"none\"\n"
                    "[engine.storage]\n"
                    "directory = \"" + ctl_store.string() + "\"\n"
                    "confirmation = \"appended\"\n"
                    "[[listeners]]\n"
                    "name = \"main\"\n"
                    "endpoint = \"127.0.0.1:0\"\n"
                    "[[sessions]]\n"
                    "name = \"s2\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL2_UPDATED\"\n");
                const auto rel_restart = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "reload"}, 1).stdout_text;
                CHECK(rel_restart.find("\"ok\":false") != std::string::npos);
                CHECK(rel_restart.find("\"requires_restart\":true") != std::string::npos);

                // Also verify newly-added engine/listener fields trigger requires_restart:true:
                // max_pending_messages, idle_spin_iterations, engine.queued.worker_threads, listener.backlog.
                for (const std::string& extra : {
                    std::string{"max_pending_messages = 512\n"},
                    std::string{"idle_spin_iterations = 200\n"},
                    std::string{"[engine.queued]\nworker_threads = 4\n"},
                }) {
                    write_cfg(ctl_cfg,
                        "version = 1\n"
                        "[engine]\n"
                        "dispatch = \"inline\"\n"
                        "schema = \"none\"\n" + extra +
                        "[engine.storage]\n"
                        "directory = \"" + ctl_store.string() + "\"\n"
                        "confirmation = \"appended\"\n"
                        "[[listeners]]\n"
                        "name = \"main\"\n"
                        "endpoint = \"127.0.0.1:0\"\n"
                        "[[sessions]]\n"
                        "name = \"s2\"\n"
                        "role = \"acceptor\"\n"
                        "listener = \"main\"\n"
                        "transport = \"FIX.4.4\"\n"
                        "local_comp_id = \"GW\"\n"
                        "remote_comp_id = \"CL2_UPDATED\"\n");
                    const auto rr = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "reload"}, 1).stdout_text;
                    CHECK(rr.find("\"ok\":false") != std::string::npos);
                    CHECK(rr.find("\"requires_restart\":true") != std::string::npos);
                }
                write_cfg(ctl_cfg,
                    "version = 1\n"
                    "[engine]\n"
                    "dispatch = \"inline\"\n"
                    "schema = \"none\"\n"
                    "[engine.storage]\n"
                    "directory = \"" + ctl_store.string() + "\"\n"
                    "confirmation = \"appended\"\n"
                    "[[listeners]]\n"
                    "name = \"main\"\n"
                    "endpoint = \"127.0.0.1:0\"\n"
                    "backlog = 256\n"
                    "[[sessions]]\n"
                    "name = \"s2\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL2_UPDATED\"\n");
                const auto rr_backlog = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "reload"}, 1).stdout_text;
                CHECK(rr_backlog.find("\"ok\":false") != std::string::npos);
                CHECK(rr_backlog.find("\"requires_restart\":true") != std::string::npos);

                // 4d: failed in-place update must automatically roll back to the previous live session!
                // Add s3 first, then try swapping s2 & s3 comp IDs (s2 update collides with live s3 -> rolls back!).
                write_cfg(ctl_cfg,
                    "version = 1\n"
                    "[engine]\n"
                    "dispatch = \"inline\"\n"
                    "schema = \"none\"\n"
                    "[engine.storage]\n"
                    "directory = \"" + ctl_store.string() + "\"\n"
                    "confirmation = \"appended\"\n"
                    "[[listeners]]\n"
                    "name = \"main\"\n"
                    "endpoint = \"127.0.0.1:0\"\n"
                    "[[sessions]]\n"
                    "name = \"s2\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL2_UPDATED\"\n"
                    "[[sessions]]\n"
                    "name = \"s3\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL3\"\n");
                const auto rel_s3 = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "reload"}).stdout_text;
                CHECK(rel_s3.find("\"ok\":true") != std::string::npos);
                CHECK(rel_s3.find("\"added\":[\"s3\"]") != std::string::npos);

                write_cfg(ctl_cfg,
                    "version = 1\n"
                    "[engine]\n"
                    "dispatch = \"inline\"\n"
                    "schema = \"none\"\n"
                    "[engine.storage]\n"
                    "directory = \"" + ctl_store.string() + "\"\n"
                    "confirmation = \"appended\"\n"
                    "[[listeners]]\n"
                    "name = \"main\"\n"
                    "endpoint = \"127.0.0.1:0\"\n"
                    "[[sessions]]\n"
                    "name = \"s2\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL3\"\n"
                    "[[sessions]]\n"
                    "name = \"s3\"\n"
                    "role = \"acceptor\"\n"
                    "listener = \"main\"\n"
                    "transport = \"FIX.4.4\"\n"
                    "local_comp_id = \"GW\"\n"
                    "remote_comp_id = \"CL2_UPDATED\"\n");
                const auto rel_rb = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "reload"}, 1).stdout_text;
                CHECK(rel_rb.find("\"ok\":false") != std::string::npos);
                CHECK(rel_rb.find("rolled back") != std::string::npos);
                // Verify rolled-back s2 still serves CL2_UPDATED live!
                {
                    auto c2_rb = tu::RawTcpSocket::connect_loopback(ctl_port);
                    c2_rb.send_all(tu::make_fix_wire("FIX.4.4", 1, "A", "CL2_UPDATED", "GW", {{98, "0"}, {108, "30"}}));
                    auto r2_rb = c2_rb.read_fix_frame(5'000);
                    CHECK(r2_rb.has_value() && (*r2_rb)["35"] == "A");
                }
                const auto rm_s3 = exec_cli(binary, root, {
                    "ctl", "--socket", ctl_sock.string(), "remove-session", "--session", "s3"}).stdout_text;
                CHECK(rm_s3.find("\"ok\":true") != std::string::npos);

                // 5. remove-session s2
                const auto rm = exec_cli(binary, root, {
                    "ctl", "--socket", ctl_sock.string(), "remove-session", "--session", "s2"}).stdout_text;
                CHECK(rm.find("\"ok\":true") != std::string::npos);

                // 6. graceful stop via ctl
                const auto stopped = exec_cli(binary, root, {"ctl", "--socket", ctl_sock.string(), "stop"}).stdout_text;
                CHECK(stopped.find("\"ok\":true") != std::string::npos);

                const auto ctl_done = ctl_srv.wait_exit(10'000);
                CHECK(ctl_done.exit_code == 0);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "cli test error: " << e.what() << '\n';
        return 1;
    }

    if (g_failures != 0) return 1;
    std::cout << "CLI offline validation, diagnostics, authentication, shutdown, telemetry, replay and secret redaction passed\n";
    return 0;
}
