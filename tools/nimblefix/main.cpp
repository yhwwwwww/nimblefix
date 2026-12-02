#include "builtin_schemas.hpp"
#include "config.hpp"
#include "control_socket.hpp"
#include "query.hpp"
#include <nimblefix/journal.hpp>
#include <nimblefix/replay.hpp>
#include <nimblefix/sharded_engine.hpp>
#include <nimblefix/telemetry.hpp>
#include <nimblefix/tls.hpp>

#if defined(NIMBLEFIX_ENABLE_XML)
#include <nimblefix/xml_schema.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
namespace nf = nimblefix;
namespace {
constexpr std::string_view version = "0.4.0";
static_assert(std::atomic<int>::is_always_lock_free);
std::atomic<int> interrupted{};
extern "C" void signal_handler(int signal) {
    interrupted.store(signal, std::memory_order_relaxed);
}

std::string quote(std::string_view text, bool binary = false) {
    std::string result{"\""};
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char c : text) {
        if (c == '"' || c == '\\') {
            result.push_back('\\');
            result.push_back(static_cast<char>(c));
        } else if (c < 0x20 || (binary && c >= 0x7f)) {
            result.append("\\u00");
            result.push_back(hex[c >> 4]);
            result.push_back(hex[c & 15]);
        } else
            result.push_back(static_cast<char>(c));
    }
    result.push_back('"');
    return result;
}

struct Arguments {
    std::string command;
    std::string operation;
    std::filesystem::path config;
    std::filesystem::path directory;
    std::filesystem::path path;
    std::filesystem::path output;
    std::filesystem::path generator;
    std::vector<std::filesystem::path> xml;
    std::string name_space{"venue"};
    std::string session_key;
    std::uint32_t duration_ms{};
    std::uint32_t samples{10'000};
    std::string bench_case{"encode"};
    std::string replay_direction{"outbound"};
    std::string replay_timing{"full"};
    double replay_speed{1.0};
    std::uint64_t replay_seq_from{1};
    std::uint64_t replay_seq_to{0};
    std::uint32_t replay_epoch{0};
    std::string replay_endpoint;
    std::string schema_name{"none"};
    std::filesystem::path control_socket;
    std::string ctl_session;
    std::string ctl_reason;
    std::uint64_t ctl_next_in{};
    std::uint64_t ctl_next_out{};
    std::vector<std::string> where_expressions;
    std::uint64_t query_limit{};
    std::uint32_t poll_ms{10};
    bool follow{};
    bool skip_admin{};
    bool json{};
    bool prometheus{};
    bool help{};
    bool print_version{};
    bool force{};
};

void help() {
    std::cout << "NimbleFIX " << version
              << "\n"
                 "Usage: nimblefix COMMAND [OPTIONS]\n"
                 "  init --directory PATH [--force]\n"
                 "  validate --config PATH [--json]\n"
                 "  run --config PATH [--control-socket PATH] [--duration-ms N] [--json]\n"
                 "  ctl --socket PATH status|activate|deactivate|logout|reconnect|reset-seq|adjust-seq|remove-session|reload|stop\n"
                 "      [--session NAME] [--reason TEXT] [--next-in N --next-out M] [--config PATH] [--json]\n"
                 "  query|tail --path PATH [--session-key KEY] [--direction inbound|outbound|both]\n"
                 "             [--seq-from N] [--seq-to M] [--epoch N] [--skip-admin] [--where EXPR]\n"
                 "             [--limit N] [--follow] [--poll-ms N] [--duration-ms N]\n"
                 "             [--schema fix42|fix43|fix44|fix50sp2|none] [--xml PATH] [--json]\n"
                 "  schema check|summary --xml PATH [--xml PATH] [--json]\n"
                 "  schema generate --xml PATH --namespace NAME --output HEADER [--generator PATH]\n"
                 "  inspect frame --path PATH [--json]\n"
                 "  inspect journal --path PATH --session-key KEY [--json]\n"
                 "  telemetry --path PATH [--json | --prometheus]\n"
                 "  replay --path PATH [--session-key KEY] [--direction inbound|outbound|both]\n"
                 "         [--timing full|original|scaled] [--speed FACTOR] [--seq-from N] [--seq-to M]\n"
                 "         [--epoch N] [--skip-admin] [--schema NAME] [--xml PATH] [--endpoint HOST:PORT] [--json]\n"
                 "  doctor [--config PATH] [--json]\n"
                 "  bench --case encode|parse [--samples N] [--json] (optional benchmark build)\n"
                 "  --help | --version\n";
}

bool parse(int argc, char **argv, Arguments &args) {
    if (argc == 1) {
        args.help = true;
        return true;
    }
    std::set<std::string_view> supplied;
    for (int i = 1; i < argc; ++i) {
        const std::string_view value{argv[i]};
        if (value == "--help" || value == "-h") {
            args.help = true;
            continue;
        }
        if (value == "--version") {
            args.print_version = true;
            continue;
        }
        if (value.starts_with("--")) supplied.insert(value);
        if (value == "--json") {
            args.json = true;
            continue;
        }
        if (value == "--prometheus") {
            args.prometheus = true;
            continue;
        }
        if (value == "--force") {
            args.force = true;
            continue;
        }
        if (value == "--skip-admin") {
            args.skip_admin = true;
            continue;
        }
        if (value == "--follow") {
            args.follow = true;
            continue;
        }
        if (!value.starts_with('-') && args.command.empty()) {
            args.command = value;
            if (args.command == "tail") args.follow = true;
            if (args.command == "query" || args.command == "tail") args.replay_direction = "both";
            continue;
        }
        if (!value.starts_with('-') && args.operation.empty() &&
            (args.command == "schema" || args.command == "inspect" || args.command == "ctl")) {
            args.operation = value;
            continue;
        }
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << value << '\n';
            return false;
        }
        const std::string_view next{argv[++i]};
        if (value == "--config")
            args.config = next;
        else if (value == "--directory")
            args.directory = next;
        else if (value == "--path")
            args.path = next;
        else if (value == "--output")
            args.output = next;
        else if (value == "--generator")
            args.generator = next;
        else if (value == "--xml")
            args.xml.emplace_back(next);
        else if (value == "--namespace")
            args.name_space = next;
        else if (value == "--session-key")
            args.session_key = next;
        else if (value == "--direction")
            args.replay_direction = next;
        else if (value == "--timing")
            args.replay_timing = next;
        else if (value == "--speed") {
            try {
                std::size_t idx = 0;
                const double val = std::stod(std::string{next}, &idx);
                if (idx != next.size() || !std::isfinite(val) || val <= 0.0) {
                    std::cerr << "--speed must be a positive number\n";
                    return false;
                }
                args.replay_speed = val;
            } catch (...) {
                std::cerr << "--speed must be a positive number\n";
                return false;
            }
        }
        else if (value == "--seq-from") {
            std::uint64_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size() || number == 0)
                return false;
            args.replay_seq_from = number;
        }
        else if (value == "--seq-to") {
            std::uint64_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size())
                return false;
            args.replay_seq_to = number;
        }
        else if (value == "--epoch") {
            std::uint32_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size())
                return false;
            args.replay_epoch = number;
        }
        else if (value == "--endpoint")
            args.replay_endpoint = next;
        else if (value == "--schema")
            args.schema_name = next;
        else if (value == "--control-socket" || value == "--socket")
            args.control_socket = next;
        else if (value == "--session")
            args.ctl_session = next;
        else if (value == "--reason")
            args.ctl_reason = next;
        else if (value == "--where")
            args.where_expressions.emplace_back(next);
        else if (value == "--limit") {
            std::uint64_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size()) return false;
            args.query_limit = number;
        }
        else if (value == "--poll-ms") {
            std::uint32_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size() || number == 0 || number > 60'000)
                return false;
            args.poll_ms = number;
        }
        else if (value == "--next-in") {
            std::uint64_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size() || number == 0)
                return false;
            args.ctl_next_in = number;
        }
        else if (value == "--next-out") {
            std::uint64_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size() || number == 0)
                return false;
            args.ctl_next_out = number;
        }
        else if (value == "--case") args.bench_case = next;
        else if (value == "--samples") {
            std::uint32_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size() || number == 0 || number > 1'000'000)
                return false;
            args.samples = number;
        }
        else if (value == "--duration-ms") {
            std::uint64_t number{};
            const auto result = std::from_chars(next.data(), next.data() + next.size(), number);
            if (result.ec != std::errc{} || result.ptr != next.data() + next.size() || number == 0 ||
                number > 86'400'000) {
                std::cerr << "--duration-ms must be an integer in 1..86400000\n";
                return false;
            }
            args.duration_ms = static_cast<std::uint32_t>(number);
        } else {
            std::cerr << "unknown option: " << value << '\n';
            return false;
        }
    }
    if (args.help || args.print_version)
        return true;
    std::set<std::string_view> allowed{"--json"};
    if (args.command == "init") allowed.insert({"--directory", "--force"});
    else if (args.command == "run") allowed.insert({"--config", "--control-socket", "--duration-ms"});
    else if (args.command == "validate" || args.command == "doctor") allowed.insert("--config");
    else if (args.command == "inspect") allowed.insert({"--path", "--session-key"});
    else if (args.command == "telemetry") allowed.insert({"--path", "--prometheus"});
    else if (args.command == "query" || args.command == "tail") allowed.insert({
        "--path", "--session-key", "--direction", "--seq-from", "--seq-to", "--epoch",
        "--skip-admin", "--where", "--limit", "--follow", "--poll-ms", "--duration-ms",
        "--schema", "--xml"});
    else if (args.command == "ctl") allowed.insert({
        "--socket", "--control-socket", "--session", "--reason", "--next-in", "--next-out", "--config"});
    else if (args.command == "replay") allowed.insert({
        "--path", "--session-key", "--direction", "--timing", "--speed",
        "--seq-from", "--seq-to", "--epoch", "--skip-admin", "--schema", "--xml", "--endpoint"});
    else if (args.command == "schema") {
        allowed.insert("--xml");
        if (args.operation == "generate") allowed.insert({"--output", "--namespace", "--generator"});
    } else if (args.command == "bench") allowed.insert({"--case", "--samples"});
    for (const auto option : supplied) if (!allowed.contains(option)) {
        std::cerr << "option " << option << " is not supported by this command\n";
        return false;
    }
    if (args.command == "bench") return args.bench_case == "encode" || args.bench_case == "parse";
    if (args.command == "init")
        return !args.directory.empty();
    if (args.command == "validate" || args.command == "run")
        return !args.config.empty();
    if (args.command == "doctor")
        return true;
    if (args.command == "inspect")
        return !args.path.empty() &&
               (args.operation == "frame" || (args.operation == "journal" && !args.session_key.empty()));
    if (args.command == "telemetry")
        return !args.path.empty();
    if (args.command == "query" || args.command == "tail") {
        const bool dir_ok = args.replay_direction == "inbound" ||
                            args.replay_direction == "outbound" ||
                            args.replay_direction == "both";
        return !args.path.empty() && dir_ok;
    }
    if (args.command == "ctl") {
        if (args.control_socket.empty() || args.operation.empty()) return false;
        if (args.operation == "status" || args.operation == "sessions" ||
            args.operation == "stop" || args.operation == "reload") return true;
        if (args.operation == "activate" || args.operation == "deactivate" ||
            args.operation == "logout" || args.operation == "reconnect" ||
            args.operation == "reset-seq" || args.operation == "remove-session")
            return !args.ctl_session.empty();
        if (args.operation == "adjust-seq")
            return !args.ctl_session.empty() && args.ctl_next_in != 0 && args.ctl_next_out != 0;
        return false;
    }
    if (args.command == "replay") {
        const bool dir_ok = args.replay_direction == "inbound" ||
                            args.replay_direction == "outbound" ||
                            args.replay_direction == "both";
        const bool timing_ok = args.replay_timing == "full" ||
                               args.replay_timing == "original" ||
                               args.replay_timing == "scaled";
        return !args.path.empty() && dir_ok && timing_ok;
    }
    if (args.command == "schema")
        return !args.xml.empty() && (args.operation == "check" || args.operation == "summary" ||
                                     (args.operation == "generate" && !args.output.empty()));
    std::cerr << "unknown or incomplete command\n";
    return false;
}

int errors(const nf::ConfigLoadResult &loaded, bool json) {
    if (json)
        std::cerr << nf::diagnostics_json(loaded.diagnostics) << '\n';
    else
        for (const auto &error : loaded.diagnostics) {
            std::cerr << error.source.string() << ':' << error.line << ':' << error.column << ": "
                      << error.status.message() << " [" << error.field << "]\n"
                      << "  received: " << error.received << "\n  expected: " << error.expected
                      << "\n  fix: " << error.fix << '\n';
        }
    return 2;
}

int problem(const Arguments& args, nf::Status status, std::string_view explanation, int exit_code = 2) {
    if (args.json)
        std::cerr << "{\"operation\":" << quote(args.command) << ",\"code\":" << static_cast<unsigned>(status.code)
            << ",\"message\":" << quote(status.message()) << ",\"detail\":" << quote(explanation) << "}\n";
    else std::cerr << status.message() << ": " << explanation << '\n';
    return exit_code;
}

struct ResolvedSchemaBinding {
    const nf::SchemaDescriptor* descriptor{};
    nf::WireHints hints{};
};

struct ApplicationSchema {
    std::vector<std::shared_ptr<const void>> owners;
    ResolvedSchemaBinding engine_default{};
    std::map<std::string, ResolvedSchemaBinding> session_overrides{};
};

int resolve_single_schema(std::string_view schema_name,
                          const std::vector<std::filesystem::path>& dictionaries,
                          const Arguments& args,
                          std::vector<std::shared_ptr<const void>>& owners,
                          ResolvedSchemaBinding& result) {
    if (schema_name != "none") {
        if (schema_name != "fix42" && schema_name != "fix43" &&
            schema_name != "fix44" && schema_name != "fix50sp2") {
            return problem(args, {nf::ErrorCode::invalid_config},
                "unsupported schema '" + std::string{schema_name} + "' (expected none, fix42, fix43, fix44 or fix50sp2)");
        }
        const auto builtin = nf::cli_builtin::find_standard_schema(schema_name);
        if (builtin.descriptor == nullptr) {
            return problem(args, {nf::ErrorCode::unsupported},
                "this build does not contain the generated " + std::string{schema_name} + " schema");
        }
        result.descriptor = builtin.descriptor;
        result.hints = builtin.hints;
    }
    if (dictionaries.empty()) return 0;
#if defined(NIMBLEFIX_ENABLE_XML)
    std::vector<std::string> owned;
    std::vector<std::string_view> paths;
    owned.reserve(dictionaries.size());
    for (const auto& path : dictionaries) owned.push_back(path.string());
    for (const auto& path : owned) paths.push_back(path);
    auto schema = std::make_shared<nf::XmlSchema>();
    nf::XmlSchemaDiagnostic diagnostic;
    const auto loaded = nf::load_xml_schema(paths, *schema, diagnostic);
    if (!loaded.ok()) {
        if (args.json)
            std::cerr << "{\"code\":" << static_cast<unsigned>(loaded.code) << ",\"source\":" << quote(diagnostic.source)
                << ",\"line\":" << diagnostic.line << ",\"column\":" << diagnostic.column
                << ",\"message\":" << quote(diagnostic.message) << "}\n";
        else std::cerr << diagnostic.source << ':' << diagnostic.line << ':' << diagnostic.column << ": " << diagnostic.message << '\n';
        return 2;
    }
    if (result.descriptor != nullptr && !nf::check_schema_fingerprint(*result.descriptor, *schema).ok())
        return problem(args, {nf::ErrorCode::schema_mismatch},
            "XML fingerprint " + std::string{schema->fingerprint()} + " differs from generated fingerprint " +
            std::string{result.descriptor->fingerprint} + "; regenerate the C++ binding from the same XML");
    result.descriptor = &schema->descriptor();
    result.hints = schema->wire_hints();
    owners.push_back(std::move(schema));
    return 0;
#else
    return problem(args, {nf::ErrorCode::unsupported}, "runtime XML requires the optional XML component");
#endif
}

int validate_application_versions(const nf::ConfigDocument& configuration, const Arguments& args,
    const ApplicationSchema& schema) {
    const auto effective_desc = [&](const std::string& name) -> const nf::SchemaDescriptor* {
        if (const auto it = schema.session_overrides.find(name); it != schema.session_overrides.end()) {
            return it->second.descriptor;
        }
        return schema.engine_default.descriptor;
    };
    for (const auto& session : configuration.initiators) {
        if (const auto* desc = effective_desc(session.name);
            desc != nullptr && !desc->matches_session(session.settings.version, session.settings.default_appl_ver_id)) {
            return problem(args, {nf::ErrorCode::unsupported_protocol, nf::tag::begin_string},
                "dictionary version does not match initiator " + session.name);
        }
    }
    for (const auto& session : configuration.acceptors) {
        if (const auto* desc = effective_desc(session.name);
            desc != nullptr && !desc->matches_session(session.settings.version, session.settings.default_appl_ver_id)) {
            return problem(args, {nf::ErrorCode::unsupported_protocol, nf::tag::begin_string},
                "dictionary version does not match acceptor " + session.name);
        }
    }
    return 0;
}

int load_application_schema(const nf::ConfigDocument& configuration, const Arguments& args, ApplicationSchema& result) {
    const int rc = resolve_single_schema(configuration.schema, configuration.dictionaries,
                                         args, result.owners, result.engine_default);
    if (rc != 0) return rc;
    for (const auto& sc : configuration.session_schemas) {
        ResolvedSchemaBinding sub{};
        const int src = resolve_single_schema(sc.schema, sc.dictionaries, args, result.owners, sub);
        if (src != 0) return src;
        result.session_overrides[sc.session_name] = sub;
    }
    return validate_application_versions(configuration, args, result);
}

int check_schema(const Arguments& args) {
    nf::ConfigDocument configuration;
    for (const auto& path : args.xml) configuration.dictionaries.push_back(std::filesystem::absolute(path));
    ApplicationSchema schema;
    const auto checked = load_application_schema(configuration, args, schema);
    if (checked != 0) return checked;
    const auto& descriptor = *schema.engine_default.descriptor;
    if (args.json)
        std::cout << "{\"valid\":true,\"type\":" << quote(descriptor.type) << ",\"version\":" << quote(descriptor.version)
            << ",\"fingerprint\":" << quote(descriptor.fingerprint) << ",\"fields\":" << descriptor.fields.size()
            << ",\"messages\":" << descriptor.messages.size() << ",\"groups\":" << descriptor.groups.size() << "}\n";
    else std::cout << "XML schema valid: " << descriptor.type << '.' << descriptor.version << "; fields="
        << descriptor.fields.size() << " messages=" << descriptor.messages.size() << " groups=" << descriptor.groups.size()
        << " fingerprint=" << descriptor.fingerprint << '\n';
    return 0;
}

bool write_new(const std::filesystem::path &path, std::string_view data) {
    const auto descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (descriptor < 0)
        return false;
    std::size_t written = 0;
    while (written < data.size()) {
        const auto count = ::write(descriptor, data.data() + written, data.size() - written);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            ::close(descriptor);
            return false;
        }
        written += static_cast<std::size_t>(count);
    }
    return ::close(descriptor) == 0;
}

int init(const Arguments &args) {
    const auto directory = std::filesystem::absolute(args.directory);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        std::cerr << "cannot create configuration directory\n";
        return 1;
    }
    const auto acceptor = directory / "acceptor.toml";
    const auto initiator = directory / "initiator.toml";
    if (std::filesystem::exists(acceptor) || std::filesystem::exists(initiator)) {
        if (!args.force) {
            std::cerr << "configuration exists; use --force to replace these two files\n";
            return 2;
        }
        std::filesystem::remove(acceptor, error);
        if (error)
            return 1;
        std::filesystem::remove(initiator, error);
        if (error)
            return 1;
    }
    constexpr std::string_view sell =
        "version = 1\n[engine]\ndispatch = \"inline\"\nschema = \"none\"\n"
        "[engine.storage]\ndirectory = \"./state/sell\"\nconfirmation = \"appended\"\n"
        "[[listeners]]\nname = \"main\"\nendpoint = \"127.0.0.1:9876\"\n"
        "[[sessions]]\nname = \"buy-side\"\nrole = \"acceptor\"\nlistener = \"main\"\n"
        "transport = \"FIX.4.4\"\nlocal_comp_id = \"SELL\"\nremote_comp_id = \"BUY\"\n";
    constexpr std::string_view buy =
        "version = 1\n[engine]\ndispatch = \"inline\"\nschema = \"none\"\n"
        "[engine.storage]\ndirectory = \"./state/buy\"\nconfirmation = \"appended\"\n"
        "[[sessions]]\nname = \"venue-a\"\nrole = \"initiator\"\ntransport = \"FIX.4.4\"\n"
        "sender_comp_id = \"BUY\"\ntarget_comp_id = \"SELL\"\nendpoint = \"127.0.0.1:9876\"\n";
    if (!write_new(acceptor, sell) || !write_new(initiator, buy)) {
        std::cerr << "could not write both configuration files\n";
        return 1;
    }
    if (args.json)
        std::cout << "{\"acceptor\":" << quote(acceptor.string())
                  << ",\"initiator\":" << quote(initiator.string()) << "}\n";
    else
        std::cout << "Created " << acceptor << " and " << initiator << '\n';
    return 0;
}

std::filesystem::path find_generator(const Arguments &args) {
    if (!args.generator.empty())
        return std::filesystem::absolute(args.generator);
    std::array<char, 4096> buffer;
    const auto count = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
    if (count <= 0 || static_cast<std::size_t>(count) >= buffer.size())
        return {};
    const auto directory =
        std::filesystem::path{std::string{buffer.data(), static_cast<std::size_t>(count)}}.parent_path();
    for (const auto &candidate : {directory / "nimblefix-schema-gen",
                                  directory.parent_path() / "bin/nimblefix-schema-gen"})
        if (std::filesystem::is_regular_file(candidate))
            return candidate;
    return {};
}

int generate_schema(const Arguments &args) {
    const auto generator = find_generator(args);
    if (generator.empty()) {
        std::cerr << "installed schema generator (nimblefix-schema-gen) is missing; set --generator PATH\n";
        return 1;
    }
    std::vector<std::string> values{generator.string(),
                                    "--namespace", args.name_space,
                                    "--output",    std::filesystem::absolute(args.output).string()};
    for (const auto &xml : args.xml)
        values.push_back(std::filesystem::absolute(xml).string());
    std::vector<char *> arguments;
    for (auto &value : values)
        arguments.push_back(value.data());
    arguments.push_back(nullptr);
    pid_t child{};
    const auto spawned = ::posix_spawn(&child, generator.c_str(), nullptr, nullptr, arguments.data(), environ);
    if (spawned != 0) {
        std::cerr << "could not start C++ schema generator\n";
        return 1;
    }
    int status{};
    while (::waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return 1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 2;
}

int benchmark(const Arguments& args) {
#if defined(NIMBLEFIX_ENABLE_BENCH)
    auto message = nf::message<"D">().set<11>("CLI-BENCH").set<55>("AAPL")
        .set<54>('1').set<38>(100).set<40>('2').set<44>(nf::Decimal{15025, 2});
    nf::SessionHeader header{"BUY", "SELL", 1, "20261031-12:00:00.000"};
    std::array<char, 2048> output{};
    auto encoded = nf::encode_fix(message.view(), header, output);
    if (!encoded.ok()) return problem(args, encoded.status(), "cannot prepare benchmark frame", 1);
    const std::string wire{output.data(), encoded.value()};
    std::array<nf::FieldView, 64> fields{};
    std::vector<std::uint64_t> samples(args.samples);
    std::uint64_t observed = 0;
    for (std::size_t iteration = 0; iteration < samples.size() + 1000; ++iteration) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        const auto begin = std::chrono::steady_clock::now();
        if (args.bench_case == "encode") {
            header.msg_seq_num = iteration + 1;
            encoded = nf::encode_fix(message.view(), header, output);
            if (!encoded.ok()) return problem(args, encoded.status(), "benchmark encoding failed", 1);
            observed += encoded.value() + static_cast<unsigned char>(output[0]);
        } else {
            nf::FrameView frame;
            nf::FlatMessageView flat;
            auto status = nf::inspect_frame(wire, frame);
            if (status.ok()) status = nf::parse_flat(frame, fields, flat);
            if (!status.ok()) return problem(args, status, "benchmark parsing failed", 1);
            observed += flat.fields().size();
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
        const auto end = std::chrono::steady_clock::now();
        if (iteration >= 1000)
            samples[iteration - 1000] = std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
    }
    std::sort(samples.begin(), samples.end());
    const auto quantile = [&](std::size_t percent) { return samples[(samples.size() - 1) * percent / 100]; };
    if (args.json)
        std::cout << "{\"boundary\":\"codec\",\"case\":" << quote(args.bench_case)
            << ",\"samples\":" << samples.size() << ",\"warmup\":1000,\"unit\":\"ns\",\"p50\":" << quantile(50)
            << ",\"p99\":" << quantile(99) << ",\"max\":" << samples.back() << ",\"checksum\":" << observed << "}\n";
    else std::cout << "codec " << args.bench_case << " samples=" << samples.size()
        << " p50=" << quantile(50) << "ns p99=" << quantile(99) << "ns max=" << samples.back() << "ns\n";
    return 0;
#else
    return problem(args, {nf::ErrorCode::unsupported}, "enable the optional benchmarks build component");
#endif
}

int inspect_frame(const Arguments &args) {
    std::error_code error;
    const auto size = std::filesystem::file_size(args.path, error);
    if (error || size > 64U * 1024U * 1024U) {
        std::cerr << "frame input must be a readable file at most 64 MiB\n";
        return 2;
    }
    std::ifstream input(args.path, std::ios::binary);
    std::string wire{std::istreambuf_iterator<char>{input}, {}};
    std::size_t consumed = 0, frames = 0;
    std::string json_output;
    if (args.json) {
        json_output.reserve(wire.size() * 2 + 2);
        json_output.push_back('[');
    }
    while (consumed < wire.size()) {
        nf::FrameView frame;
        const auto inspected = nf::inspect_frame(std::string_view{wire}.substr(consumed), frame);
        if (!inspected.ok()) {
            std::cerr << "invalid frame at byte " << consumed << ": " << inspected.message() << '\n';
            return 1;
        }
        std::vector<nf::FieldView> scratch(frame.bytes.size() / 3 + 1);
        nf::FlatMessageView message;
        const auto parsed = nf::parse_flat(frame, scratch, message);
        if (!parsed.ok()) {
            std::cerr << parsed.message() << '\n';
            return 1;
        }
        const auto type = message.find_unique(nf::tag::msg_type);
        const bool logon = type.ok() && type.value().value == nf::msg_type::logon;
        if (args.json) {
            if (frames != 0)
                json_output.push_back(',');
            json_output += "{\"offset\":" + std::to_string(consumed) +
                           ",\"bytes\":" + std::to_string(frame.consumed) + ",\"fields\":[";
        } else
            std::cout << "frame offset=" << consumed << " bytes=" << frame.consumed << '\n';
        std::size_t index = 0;
        for (const auto &field : message.fields()) {
            const bool hidden =
                logon && field.tag != nf::tag::begin_string && field.tag != nf::tag::body_length &&
                field.tag != nf::tag::check_sum && field.tag != nf::tag::msg_type &&
                field.tag != nf::tag::msg_seq_num && field.tag != nf::tag::sender_comp_id &&
                field.tag != nf::tag::target_comp_id && field.tag != nf::tag::sending_time &&
                field.tag != nf::tag::encrypt_method && field.tag != nf::tag::heart_bt_int;
            const std::string_view value = hidden ? std::string_view{"<redacted>"} : field.value;
            if (args.json) {
                if (index++ != 0)
                    json_output.push_back(',');
                json_output += "{\"tag\":" + std::to_string(field.tag) + ",\"value\":" + quote(value, true) + '}';
            } else
                std::cout << "  " << field.tag << '=' << (hidden ? "<redacted>" : quote(value, true)) << '\n';
        }
        if (args.json)
            json_output += "]}";
        consumed += frame.consumed;
        ++frames;
    }
    if (args.json) {
        json_output += "]\n";
        std::cout << json_output;
    }
    return 0;
}

int show_telemetry(const Arguments &args) {
    auto opened = nf::TelemetryReader::open(std::filesystem::absolute(args.path));
    if (!opened.ok()) {
        return problem(args, opened.status(), "cannot open mmap telemetry region", 1);
    }
    const auto &reader = opened.value();
    if (args.prometheus) {
        std::cout << reader.format_prometheus();
        return 0;
    }
    const auto snaps = reader.read_all();
    constexpr std::string_view state_names[]{
        "disconnected", "awaiting_logon", "active", "logout_pending", "closed", "failed"};
    if (args.json) {
        std::cout << "{\"pid\":" << reader.writer_pid() << ",\"sessions\":[";
        for (std::size_t i = 0; i < snaps.size(); ++i) {
            const auto &s = snaps[i];
            if (i != 0) std::cout << ',';
            const auto st_idx = static_cast<std::size_t>(s.state);
            const auto st_name = st_idx < 6 ? state_names[st_idx] : std::string_view{"unknown"};
            std::cout << "{\"name\":" << quote(s.name)
                      << ",\"local_comp_id\":" << quote(s.local_comp_id)
                      << ",\"remote_comp_id\":" << quote(s.remote_comp_id)
                      << ",\"state\":" << quote(st_name)
                      << ",\"next_inbound_seq\":" << s.next_inbound_seq
                      << ",\"next_outbound_seq\":" << s.next_outbound_seq
                      << ",\"inbound_frames\":" << s.inbound_frames
                      << ",\"outbound_frames\":" << s.outbound_frames
                      << ",\"business_deliveries\":" << s.business_deliveries
                      << ",\"inbound_bytes\":" << s.inbound_bytes
                      << ",\"outbound_bytes\":" << s.outbound_bytes
                      << ",\"errors\":" << s.error_count
                      << ",\"unexpected_fields\":" << s.unexpected_fields
                      << ",\"active_endpoint_index\":" << s.active_endpoint_index
                      << ",\"stages\":{";
            for (std::size_t st = 0; st < static_cast<std::size_t>(nf::TelemetryStage::count); ++st) {
                if (st != 0) std::cout << ',';
                const auto &h = s.stages[st];
                std::cout << quote(nf::telemetry_stage_name(static_cast<nf::TelemetryStage>(st)))
                          << ":{\"count\":" << h.count
                          << ",\"min_ns\":" << h.min_ns
                          << ",\"p50_ns\":" << h.p50_ns
                          << ",\"p90_ns\":" << h.p90_ns
                          << ",\"p99_ns\":" << h.p99_ns
                          << ",\"p999_ns\":" << h.p999_ns
                          << ",\"p9999_ns\":" << h.p9999_ns
                          << ",\"max_ns\":" << h.max_ns << '}';
            }
            std::cout << "}}";
        }
        std::cout << "]}\n";
    } else {
        std::cout << "Telemetry writer PID=" << reader.writer_pid()
                  << " sessions=" << snaps.size() << '\n';
        for (const auto &s : snaps) {
            const auto st_idx = static_cast<std::size_t>(s.state);
            const auto st_name = st_idx < 6 ? state_names[st_idx] : std::string_view{"unknown"};
            std::cout << "  session=" << s.name << " (" << s.local_comp_id << "->" << s.remote_comp_id
                      << ") state=" << st_name
                      << " in=" << s.inbound_frames << " out=" << s.outbound_frames
                      << " deliveries=" << s.business_deliveries << " errors=" << s.error_count
                      << " unexpected_fields=" << s.unexpected_fields << '\n';
            for (std::size_t st = 0; st < static_cast<std::size_t>(nf::TelemetryStage::count); ++st) {
                const auto &h = s.stages[st];
                if (h.count == 0) continue;
                std::cout << "    stage=" << nf::telemetry_stage_name(static_cast<nf::TelemetryStage>(st))
                          << " n=" << h.count
                          << " p50=" << h.p50_ns << "ns"
                          << " p90=" << h.p90_ns << "ns"
                          << " p99=" << h.p99_ns << "ns"
                          << " p99.9=" << h.p999_ns << "ns"
                          << " p99.99=" << h.p9999_ns << "ns"
                          << " max=" << h.max_ns << "ns\n";
            }
        }
    }
    return 0;
}

int replay_journal(const Arguments &args) {
    nf::ReplayOptions opts{};
    opts.journal_path = std::filesystem::absolute(args.path);
    opts.session_key = args.session_key;
    if (args.replay_direction == "inbound") opts.direction = nf::ReplayDirection::inbound;
    else if (args.replay_direction == "both") opts.direction = nf::ReplayDirection::both;
    else opts.direction = nf::ReplayDirection::outbound;

    if (args.replay_timing == "original") opts.timing = nf::ReplayTiming::original;
    else if (args.replay_timing == "scaled") opts.timing = nf::ReplayTiming::scaled;
    else opts.timing = nf::ReplayTiming::full_speed;
    opts.speed_multiplier = args.replay_speed;
    opts.seq_from = args.replay_seq_from;
    opts.seq_to = args.replay_seq_to;
    opts.epoch_filter = args.replay_epoch;
    opts.skip_admin = args.skip_admin;

    std::vector<std::shared_ptr<const void>> schema_owners;
    if (args.schema_name != "none" || !args.xml.empty()) {
        std::vector<std::filesystem::path> abs_xml;
        abs_xml.reserve(args.xml.size());
        for (const auto& p : args.xml) abs_xml.push_back(std::filesystem::absolute(p));
        ResolvedSchemaBinding binding{};
        const int rc = resolve_single_schema(args.schema_name, abs_xml, args, schema_owners, binding);
        if (rc != 0) return rc;
        opts.wire_hints = binding.hints;
    }

    nf::Result<nf::ReplayStats> res{nf::Status{nf::ErrorCode::invalid_config}};
    if (!args.replay_endpoint.empty()) {
        std::string host;
        std::uint16_t port = 0;
        const std::string_view ep = args.replay_endpoint;
        const auto colon = ep.rfind(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= ep.size()) {
            return problem(args, {nf::ErrorCode::invalid_config}, "endpoint must be HOST:PORT or [IPv6]:PORT");
        }
        std::string_view host_sv = ep.substr(0, colon);
        if (host_sv.size() >= 2 && host_sv.front() == '[' && host_sv.back() == ']') {
            host_sv = host_sv.substr(1, host_sv.size() - 2);
        }
        host.assign(host_sv);
        const auto port_sv = ep.substr(colon + 1);
        std::uint32_t port_num = 0;
        const auto pr = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), port_num);
        if (pr.ec != std::errc{} || pr.ptr != port_sv.data() + port_sv.size() || port_num == 0 || port_num > 65535) {
            return problem(args, {nf::ErrorCode::invalid_config}, "invalid port in --endpoint");
        }
        port = static_cast<std::uint16_t>(port_num);
        res = nf::JournalReplayer::replay_to_tcp(opts, nf::TcpEndpoint{host, port});
    } else {
        res = nf::JournalReplayer::replay(opts, [](const nf::JournalRecord &, const nf::FlatMessageView *) noexcept {
            return nf::Status::success();
        });
    }

    if (!res.ok()) {
        return problem(args, res.status(), "journal replay failed", 1);
    }
    const auto &s = res.value();
    if (args.json) {
        std::cout << "{\"mode\":" << quote(args.replay_endpoint.empty() ? "offline" : "tcp")
                  << ",\"direction\":" << quote(args.replay_direction)
                  << ",\"timing\":" << quote(args.replay_timing)
                  << ",\"scanned_records\":" << s.scanned_records
                  << ",\"replayed_frames\":" << s.replayed_frames
                  << ",\"skipped_records\":" << s.skipped_records
                  << ",\"invalid_frames\":" << s.invalid_frames
                  << ",\"total_bytes\":" << s.total_bytes
                  << ",\"first_seq\":" << s.first_seq
                  << ",\"last_seq\":" << s.last_seq
                  << ",\"elapsed_ns\":" << s.elapsed_ns
                  << ",\"total_sleep_ns\":" << s.total_sleep_ns << "}\n";
    } else {
        std::cout << "Replayed " << s.replayed_frames << " frame(s) (" << s.total_bytes
                  << " bytes, seq " << s.first_seq << ".." << s.last_seq
                  << ", scanned=" << s.scanned_records << ", skipped=" << s.skipped_records
                  << ", elapsed=" << (s.elapsed_ns / 1000ULL) << "us)\n";
    }
    return 0;
}

int query_journal(const Arguments &args) {
    nf::cli::QueryOptions opts{};
    opts.path = std::filesystem::absolute(args.path);
    opts.session_key = args.session_key;
    opts.direction = args.replay_direction;
    opts.seq_from = args.replay_seq_from;
    opts.seq_to = args.replay_seq_to;
    opts.epoch = args.replay_epoch;
    opts.skip_admin = args.skip_admin;
    opts.where_expressions = args.where_expressions;
    opts.limit = args.query_limit;
    opts.follow = args.follow;
    opts.poll_ms = args.poll_ms;
    opts.duration_ms = args.duration_ms;
    opts.json = args.json;

    std::vector<std::shared_ptr<const void>> schema_owners;
    if (args.schema_name != "none" || !args.xml.empty()) {
        std::vector<std::filesystem::path> abs_xml;
        abs_xml.reserve(args.xml.size());
        for (const auto& p : args.xml) abs_xml.push_back(std::filesystem::absolute(p));
        ResolvedSchemaBinding binding{};
        const int rc = resolve_single_schema(args.schema_name, abs_xml, args, schema_owners, binding);
        if (rc != 0) return rc;
        opts.schema = binding.descriptor;
        opts.wire_hints = binding.hints;
    }

    if (opts.follow) {
        interrupted.store(0, std::memory_order_relaxed);
        struct sigaction sa{};
        sa.sa_handler = signal_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        (void)::sigaction(SIGINT, &sa, nullptr);
        (void)::sigaction(SIGTERM, &sa, nullptr);
        opts.interrupted = &interrupted;
    }

    return nf::cli::run_journal_query(opts);
}

bool contains_control_chars(std::string_view sv) noexcept {
    for (const unsigned char c : sv) {
        if (c == '\t' || c == '\n' || c == '\r' || c == '\0') return true;
    }
    return false;
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (true) {
        const std::size_t tab = line.find('\t', pos);
        if (tab == std::string_view::npos) {
            parts.push_back(line.substr(pos));
            break;
        }
        parts.push_back(line.substr(pos, tab - pos));
        pos = tab + 1;
    }
    return parts;
}

int ctl_command(const Arguments &args) {
    if (contains_control_chars(args.operation) ||
        contains_control_chars(args.ctl_session) ||
        contains_control_chars(args.ctl_reason) ||
        contains_control_chars(args.config.string())) {
        return problem(args, {nf::ErrorCode::invalid_value},
                       "control parameters cannot contain tab or newline characters");
    }

    std::string req = args.operation;
    if (args.operation == "activate" || args.operation == "reconnect" ||
        args.operation == "remove-session") {
        req.push_back('\t');
        req.append(args.ctl_session);
    } else if (args.operation == "deactivate" || args.operation == "logout" ||
               args.operation == "reset-seq") {
        req.push_back('\t');
        req.append(args.ctl_session);
        if (!args.ctl_reason.empty()) {
            req.push_back('\t');
            req.append(args.ctl_reason);
        }
    } else if (args.operation == "adjust-seq") {
        req.push_back('\t');
        req.append(args.ctl_session);
        req.push_back('\t');
        req.append(std::to_string(args.ctl_next_in));
        req.push_back('\t');
        req.append(std::to_string(args.ctl_next_out));
        if (!args.ctl_reason.empty()) {
            req.push_back('\t');
            req.append(args.ctl_reason);
        }
    } else if (args.operation == "reload") {
        if (!args.config.empty()) {
            req.push_back('\t');
            req.append(std::filesystem::absolute(args.config).string());
        }
    }

    std::string response;
    const auto st = nf::cli::control_socket_request(args.control_socket, req, response);
    if (!st.ok()) {
        return problem(args, st,
                       "failed to reach control socket " + args.control_socket.string(), 1);
    }
    std::cout << response << '\n';
    return response.find("\"ok\":true") != std::string::npos ? 0 : 1;
}

int inspect_journal(const Arguments &args) {
    nf::JournalConfig config;
    const auto path = std::filesystem::absolute(args.path).string();
    config.path = path;
    config.session_key = args.session_key;
    const auto snapshot = nf::Journal::inspect_snapshot(config);
    if (!snapshot.diagnostic.ok()) {
        std::cerr << snapshot.diagnostic.message() << '\n';
        return 1;
    }
    if (args.json)
        std::cout << "{\"format_version\":" << snapshot.format_version
                  << ",\"segments\":" << snapshot.segment_count
                  << ",\"committed_records\":" << snapshot.committed_records
                  << ",\"used_bytes\":" << snapshot.used_bytes
                  << ",\"next_inbound_seq\":" << snapshot.next_inbound_seq
                  << ",\"next_outbound_seq\":" << snapshot.next_outbound_seq
                  << ",\"checkpoint_stale\":" << (snapshot.checkpoint_stale ? "true" : "false") << "}\n";
    else
        std::cout << "format=" << snapshot.format_version << " segments=" << snapshot.segment_count
                  << " records=" << snapshot.committed_records << " bytes=" << snapshot.used_bytes
                  << " next-in=" << snapshot.next_inbound_seq << " next-out=" << snapshot.next_outbound_seq
                  << " checkpoint=" << (snapshot.checkpoint_stale ? "rebuild needed" : "valid") << '\n';
    return 0;
}

std::string canonical_tls(const nf::TlsConfig& tls) {
    std::string out;
    out += tls.enabled ? "1" : "0";
    out += '|'; out += tls.ca_file.string();
    out += '|'; out += tls.certificate_file.string();
    out += '|'; out += tls.private_key_file.string();
    out += '|'; out += tls.server_name;
    out += '|'; out += tls.require_client_certificate ? "1" : "0";
    out += '|'; out += std::to_string(tls.minimum_version);
    out += '|'; out += std::to_string(tls.handshake_timeout_ms);
    out += '|'; out += std::to_string(tls.max_certificate_bytes);
    return out;
}

std::string canonical_sock(const nf::SocketOptions& so) {
    return so.local_bind_ip + "|" + std::to_string(so.local_bind_port) + "|" +
           std::to_string(so.so_busy_poll_us) + "|" + (so.tcp_quickack ? "1" : "0") + "|" +
           std::to_string(so.send_buffer_bytes) + "|" + std::to_string(so.recv_buffer_bytes) + "|" +
           (so.reuse_port ? "1" : "0");
}

std::string canonical_settings(const nf::SessionSettings& s) {
    std::string out;
    auto push = [&](std::string_view v) {
        out += std::to_string(v.size());
        out.push_back(':');
        out.append(v);
        out.push_back('|');
    };
    push(nf::begin_string(s.version));
    push(s.qualifier);
    push(s.default_appl_ver_id);
    push(s.logon.username);
    push(s.logon.password);
    push(s.logon.request_sequence_reset ? "1" : "0");
    out += std::to_string(s.logon.extra_fields.size()) + "#";
    for (const auto& f : s.logon.extra_fields) {
        push(std::to_string(f.tag));
        push(f.value);
        push(f.sensitive ? "1" : "0");
    }
    push(std::to_string(static_cast<unsigned>(s.authentication.method)));
    push(s.authentication.username);
    push(s.authentication.password);
    push(s.authentication.require_tls ? "1" : "0");
    push(s.schedule.enabled ? "1" : "0");
    push(std::to_string(s.schedule.weekdays));
    push(std::to_string(s.schedule.start_second_utc));
    push(std::to_string(s.schedule.end_second_utc));
    push(s.schedule.reset_on_schedule_boundary ? "1" : "0");
    push(s.schedule.timezone);
    out += std::to_string(s.schedule.windows.size()) + "#";
    for (const auto& w : s.schedule.windows) {
        out += std::to_string(w.weekdays) + "," + std::to_string(w.start_second) + "," +
               std::to_string(w.end_second) + "," + std::to_string(static_cast<int>(w.start_weekday)) + "," +
               std::to_string(static_cast<int>(w.end_weekday)) + "," + std::to_string(w.chain_group) + ";";
    }
    if (s.flow_control) {
        const auto& fc = *s.flow_control;
        out += "FC:" + std::to_string(fc.max_pending_messages) + "," + std::to_string(fc.max_pending_bytes) + "," +
               std::to_string(fc.max_pending_inbound_messages) + "," + std::to_string(fc.max_pending_inbound_bytes) + "," +
               std::to_string(fc.max_pending_age_ms) + "," + std::to_string(fc.max_delivery_age_ms) + "," +
               std::to_string(fc.receive_pause_timeout_ms) + "," + std::to_string(fc.write_stall_ms) + "|";
    } else {
        out += "FC:none|";
    }
    out += (s.allow_sequence_reset ? "1" : "0");
    out += (s.emit_last_processed_seq ? "1" : "0");
    out += (s.check_sending_time ? "1" : "0");
    out += "|" + std::to_string(s.max_sending_time_skew_ms) + "|" +
           std::to_string(static_cast<unsigned>(s.timestamp_precision)) + "|" +
           (s.verify_checksum ? "1" : "0") + "|" +
           std::to_string(static_cast<unsigned>(s.unexpected_field_policy)) + "|";
    push(s.schema != nullptr ? s.schema->fingerprint : std::string_view{"none"});
    out += "WH:" + std::to_string(s.schema_wire_hints.length_data_pairs.size()) + "#";
    for (const auto& pair : s.schema_wire_hints.length_data_pairs) {
        out += std::to_string(pair.length_tag) + ":" + std::to_string(pair.data_tag) + ";";
    }
    return out;
}

std::string canonical_initiator(const nf::InitiatorConfig& cfg) {
    std::string out = "I|";
    out += std::to_string(cfg.sender_comp_id.size()) + ":" + cfg.sender_comp_id + "|";
    out += std::to_string(cfg.target_comp_id.size()) + ":" + cfg.target_comp_id + "|";
    out += cfg.endpoint.host + ":" + std::to_string(cfg.endpoint.port) + "|";
    out += std::to_string(cfg.endpoints.size()) + "#";
    for (const auto& ep : cfg.endpoints) out += ep.host + ":" + std::to_string(ep.port) + ";";
    const auto& cs = cfg.connection_strategy;
    out += "|CS:" + std::to_string(static_cast<unsigned>(cs.policy)) + "," +
           std::to_string(cs.initial_backoff_ms) + "," + std::to_string(cs.max_backoff_ms) + "," +
           std::to_string(cs.backoff_multiplier) + "," + std::to_string(cs.max_retries) + "," +
           (cs.reset_to_primary_on_success ? "1" : "0") + "," + (cs.immediate_failover ? "1" : "0") + "|";
    out += canonical_sock(cfg.socket_options) + "|" + canonical_tls(cfg.tls) + "|" + canonical_settings(cfg.settings);
    return out;
}

std::string canonical_acceptor(const nf::AcceptorConfig& cfg) {
    std::string out = "A|";
    out += std::to_string(cfg.listener.size()) + ":" + cfg.listener + "|";
    out += std::to_string(cfg.local_comp_id.size()) + ":" + cfg.local_comp_id + "|";
    out += std::to_string(cfg.remote_comp_id.size()) + ":" + cfg.remote_comp_id + "|";
    out += canonical_settings(cfg.settings);
    return out;
}

std::string canonical_engine_and_listeners(const nf::ConfigDocument& doc) {
    std::string out;
    const auto& e = doc.engine;
    out += std::to_string(doc.version) + "|" + std::to_string(static_cast<unsigned>(doc.dispatch)) + "|" +
           std::to_string(doc.shards) + "|" + (doc.isolate_handshakes ? "1" : "0") + "|" +
           std::to_string(doc.handshake_cpu_core) + "|" + doc.control_socket.string() + "|";
    for (int c : doc.cpu_cores) out += std::to_string(c) + ",";
    out += "|ST:" + e.storage.directory.string() + "," + std::to_string(e.storage.journal_capacity_bytes) + "," +
           std::to_string(e.storage.journal_max_records) + "," + std::to_string(e.storage.segment_bytes) + "," +
           std::to_string(e.storage.max_segments) + "," + std::to_string(e.storage.retain_outbound_messages) + "," +
           (e.storage.async_maintenance ? "1" : "0");
    out += "|EN:" + std::to_string(e.heartbeat_ms) + "," + std::to_string(e.connect_timeout_ms) + "," +
           std::to_string(e.reconnect_delay_ms) + "," + std::to_string(e.logon_timeout_ms) + "," +
           std::to_string(e.write_stall_ms) + "," + std::to_string(e.logout_timeout_ms) + "," +
           std::to_string(e.max_pending_age_ms) + "," + std::to_string(e.max_frame_bytes) + "," +
           std::to_string(e.max_sessions) + "," + std::to_string(e.max_pending_connections) + "," +
           std::to_string(e.max_pending_messages) + "," + std::to_string(e.max_pending_bytes) + "," +
           std::to_string(e.max_pending_inbound_messages) + "," + std::to_string(e.max_pending_inbound_bytes) + "," +
           std::to_string(e.max_pending_sender_messages) + "," + std::to_string(e.max_pending_sender_bytes) + "," +
           std::to_string(e.sender_receipt_capacity) + "," + std::to_string(e.max_producer_lanes_per_session) + "," +
           std::to_string(e.diagnostic_capacity) + "," +
           std::to_string(e.cpu_core) + "," + e.telemetry_path.string() + "," +
           (e.telemetry_stage_probes ? "1" : "0");
    out += "|Q:" + std::to_string(e.queued.worker_threads) + "," +
           std::to_string(e.queued.max_pending_callbacks) + "," +
           std::to_string(e.queued.max_pending_callback_bytes) + "," +
           std::to_string(static_cast<unsigned>(e.queued.delivery_strategy));
    const auto& td = e.io_backend.tcpdirect_config;
    out += "|IO:" + std::to_string(static_cast<unsigned>(e.io_backend.kind)) + "," +
           std::to_string(static_cast<unsigned>(e.io_backend.idle_strategy)) + "," +
           std::to_string(e.io_backend.idle_spin_iterations) + "," +
           std::to_string(e.io_backend.idle_yield_iterations) + "," +
           td.interface + "," + std::to_string(static_cast<unsigned>(td.ctpio_mode)) + "," +
           std::to_string(td.rx_ring_max) + "," + std::to_string(td.tx_ring_max) + "," +
           std::to_string(td.max_tcp_endpoints) + "," + std::to_string(td.alt_count) + "," +
           std::to_string(td.reactor_spin_count) + "," + (td.tcp_delayed_ack ? "1" : "0") + "," +
           (td.rx_timestamping ? "1" : "0") + "," + (td.tx_timestamping ? "1" : "0");
    std::map<std::string, std::string> lmap;
    for (const auto& l : doc.listeners) {
        std::string ls = l.endpoint.host + ":" + std::to_string(l.endpoint.port) + "|" +
                         std::to_string(l.backlog) + "|" +
                         canonical_tls(l.tls) + "|" + canonical_sock(l.socket_options) + "|" +
                         std::to_string(l.accept_filter.max_connections_per_sec) + "," +
                         std::to_string(l.accept_filter.burst_size) + "," +
                         std::to_string(l.accept_filter.per_ip_max_connections_per_sec) + "," +
                         std::to_string(l.accept_filter.per_ip_burst_size) + "|";
        for (const auto& ip : l.accept_filter.ip_allowlist) ls += ip + ",";
        lmap[l.name] = std::move(ls);
    }
    out += "|L:" + std::to_string(lmap.size()) + "#";
    for (const auto& [k, v] : lmap) out += k + "=" + v + ";";
    return out;
}

template <class EngineInstance>
int run_engine_instance(EngineInstance &engine, const nf::ConfigDocument &configuration, const Arguments &args) {
    std::atomic<std::uint64_t> active{}, received{}, error_count{};
    const auto message_handler = engine.on_message([&](auto &, const nf::FlatMessageView &) {
        received.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    });
    auto active_handler = engine.on_session_active([&](auto &) {
        active.fetch_add(1, std::memory_order_relaxed);
        return nf::Status::success();
    });
    auto error_handler = engine.on_error([&](const nf::ErrorEvent &event) {
        error_count.fetch_add(1, std::memory_order_relaxed);
        if (args.json)
            std::cerr << "{\"event\":\"error\",\"session\":" << quote(event.session_name)
                      << ",\"operation\":" << quote(event.operation) << ",\"code\":" << static_cast<unsigned>(event.status.code)
                      << ",\"message\":" << quote(event.status.message()) << "}\n";
        else
            std::cerr << event.session_name << ": " << event.status.message() << '\n';
    });
    if (!message_handler.ok() || !active_handler.ok() || !error_handler.ok())
        return 1;
    for (const auto &config : configuration.listeners)
        if (!engine.add_listener(config).ok())
            return 2;
    for (const auto &config : configuration.initiators)
        if (!engine.add_initiator(config).ok())
            return 2;
    for (const auto &config : configuration.acceptors)
        if (!engine.add_acceptor(config).ok())
            return 2;
    const auto valid = engine.validate();
    if (!valid.ok()) {
        std::cerr << valid.message() << '\n';
        return 2;
    }
    struct sigaction sa{};
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)::sigaction(SIGINT, &sa, nullptr);
    (void)::sigaction(SIGTERM, &sa, nullptr);
    std::atomic<bool> done{};
    nf::Status status;
    std::thread owner([&] {
        status = engine.run();
        done.store(true, std::memory_order_release);
    });
    struct ThreadJoinGuard {
        std::thread& t;
        EngineInstance& eng;
        ~ThreadJoinGuard() {
            if (t.joinable()) {
                eng.request_stop();
                t.join();
            }
        }
    } owner_guard{owner, engine};
    const auto start = std::chrono::steady_clock::now();
    std::set<std::string> published_listeners;
    std::map<std::string, nf::SessionState> displayed_states;
    struct LiveSessionEntry {
        std::string sig;
        std::optional<nf::InitiatorConfig> initiator;
        std::optional<nf::AcceptorConfig> acceptor;
    };
    std::map<std::string, LiveSessionEntry> live_sessions;
    for (const auto& s : configuration.initiators)
        live_sessions[s.name] = LiveSessionEntry{canonical_initiator(s), s, std::nullopt};
    for (const auto& s : configuration.acceptors)
        live_sessions[s.name] = LiveSessionEntry{canonical_acceptor(s), std::nullopt, s};
    const auto restore_live_session = [&](const LiveSessionEntry& old_entry) noexcept -> nf::Status {
        if (old_entry.initiator) return engine.add_initiator(*old_entry.initiator).status();
        if (old_entry.acceptor) return engine.add_acceptor(*old_entry.acceptor).status();
        return nf::Status{nf::ErrorCode::invalid_config};
    };
    const std::string active_engine_listener_sig = canonical_engine_and_listeners(configuration);
    std::vector<ApplicationSchema> reloaded_schemas;

    const std::filesystem::path control_path =
        !args.control_socket.empty() ? std::filesystem::absolute(args.control_socket)
                                     : configuration.control_socket;
    nf::cli::ControlSocketServer ctl_server;
    if (!control_path.empty()) {
        const auto bound = ctl_server.bind(control_path);
        if (!bound.ok()) {
            engine.request_stop();
            owner.join();
            return problem(args, bound,
                           "cannot bind control socket " + control_path.string(), 1);
        }
        if (args.json) {
            std::cout << "{\"event\":\"control_socket\",\"path\":"
                      << quote(control_path.string()) << "}\n";
        } else {
            std::cout << "CONTROL_SOCKET " << control_path.string() << '\n';
        }
        std::cout.flush();
    }

    bool ctl_stop_requested = false;
    const auto handle_ctl = [&](std::string_view request_line) -> std::string {
        const auto parts = split_tabs(request_line);
        if (parts.empty() || parts[0].empty()) {
            return "{\"ok\":false,\"error\":\"empty command\"}";
        }
        const std::string_view op = parts[0];
        const auto status_json = [&](nf::Status st, std::string_view detail = {}) -> std::string {
            if (st.ok()) {
                std::string out = "{\"ok\":true,\"command\":" + quote(op);
                if (!detail.empty()) out += ",\"detail\":" + quote(detail);
                out.push_back('}');
                return out;
            }
            return "{\"ok\":false,\"command\":" + quote(op) +
                   ",\"code\":" + std::to_string(static_cast<unsigned>(st.code)) +
                   ",\"error\":" + quote(detail.empty() ? st.message() : detail) + "}";
        };

        if (op == "status" || op == "sessions") {
            constexpr std::string_view state_names[]{
                "disconnected", "awaiting_logon", "active", "logout_pending", "closed", "failed"};
            std::string out = "{\"ok\":true,\"sessions\":[";
            bool first = true;
            for (const auto& [name, _entry] : live_sessions) {
                const auto snap_res = engine.snapshot(name);
                if (!snap_res.ok()) continue;
                const auto& s = snap_res.value();
                if (!first) out.push_back(',');
                first = false;
                const auto st_idx = static_cast<std::size_t>(s.state);
                const auto st_name = st_idx < 6 ? state_names[st_idx] : std::string_view{"unknown"};
                out += "{\"name\":" + quote(s.name) +
                       ",\"state\":" + quote(st_name) +
                       ",\"deactivated\":" + (s.deactivated ? "true" : "false") +
                       ",\"generation\":" + std::to_string(s.generation) +
                       ",\"next_inbound_seq\":" + std::to_string(s.next_inbound_seq) +
                       ",\"next_outbound_seq\":" + std::to_string(s.next_outbound_seq) +
                       ",\"received_frames\":" + std::to_string(s.received_frames) +
                       ",\"business_deliveries\":" + std::to_string(s.business_deliveries) +
                       ",\"pending_messages\":" + std::to_string(s.pending_messages) + "}";
            }
            out += "]}";
            return out;
        }
        if (op == "stop") {
            ctl_stop_requested = true;
            engine.request_stop();
            return "{\"ok\":true,\"command\":\"stop\"}";
        }
        if (op == "activate") {
            if (parts.size() < 2 || parts[1].empty())
                return status_json({nf::ErrorCode::invalid_value}, "missing session name");
            return status_json(engine.activate_session(parts[1]), parts[1]);
        }
        if (op == "deactivate") {
            if (parts.size() < 2 || parts[1].empty())
                return status_json({nf::ErrorCode::invalid_value}, "missing session name");
            const std::string_view reason = parts.size() >= 3 ? parts[2] : std::string_view{};
            return status_json(engine.deactivate_session(parts[1], reason), parts[1]);
        }
        if (op == "logout") {
            if (parts.size() < 2 || parts[1].empty())
                return status_json({nf::ErrorCode::invalid_value}, "missing session name");
            const std::string_view reason = parts.size() >= 3 ? parts[2] : std::string_view{};
            return status_json(engine.request_logout(parts[1], reason), parts[1]);
        }
        if (op == "reconnect") {
            if (parts.size() < 2 || parts[1].empty())
                return status_json({nf::ErrorCode::invalid_value}, "missing session name");
            return status_json(engine.request_reconnect(parts[1]), parts[1]);
        }
        if (op == "reset-seq") {
            if (parts.size() < 2 || parts[1].empty())
                return status_json({nf::ErrorCode::invalid_value}, "missing session name");
            const std::string_view reason =
                (parts.size() >= 3 && !parts[2].empty()) ? parts[2] : std::string_view{"admin sequence reset"};
            return status_json(engine.request_sequence_reset(parts[1], reason), parts[1]);
        }
        if (op == "adjust-seq") {
            if (parts.size() < 4 || parts[1].empty())
                return status_json({nf::ErrorCode::invalid_value}, "missing adjust-seq arguments");
            std::uint64_t next_in = 0, next_out = 0;
            const auto r1 = std::from_chars(parts[2].data(), parts[2].data() + parts[2].size(), next_in);
            const auto r2 = std::from_chars(parts[3].data(), parts[3].data() + parts[3].size(), next_out);
            if (r1.ec != std::errc{} || r1.ptr != parts[2].data() + parts[2].size() || next_in == 0 ||
                r2.ec != std::errc{} || r2.ptr != parts[3].data() + parts[3].size() || next_out == 0) {
                return status_json({nf::ErrorCode::invalid_value}, "invalid sequence numbers");
            }
            const std::string_view reason =
                (parts.size() >= 5 && !parts[4].empty()) ? parts[4] : std::string_view{"admin sequence adjust"};
            return status_json(engine.adjust_sequences(parts[1], next_in, next_out, reason), parts[1]);
        }
        if (op == "remove-session") {
            if (parts.size() < 2 || parts[1].empty())
                return status_json({nf::ErrorCode::invalid_value}, "missing session name");
            const auto st = engine.remove_session(parts[1]);
            if (st.ok()) {
                live_sessions.erase(std::string{parts[1]});
                displayed_states.erase(std::string{parts[1]});
            }
            return status_json(st, parts[1]);
        }
        if (op == "reload") {
            const std::filesystem::path reload_path =
                (parts.size() >= 2 && !parts[1].empty())
                    ? std::filesystem::path{parts[1]}
                    : std::filesystem::absolute(args.config);
            const auto loaded = nf::load_config(reload_path);
            if (!loaded.ok()) {
                return "{\"ok\":false,\"command\":\"reload\",\"error\":\"config validation failed\"}";
            }
            ApplicationSchema reload_schema;
            if (load_application_schema(*loaded.document, args, reload_schema) != 0) {
                return "{\"ok\":false,\"command\":\"reload\",\"error\":\"schema validation failed\"}";
            }
            nf::ConfigDocument doc = *loaded.document;
            if (canonical_engine_and_listeners(doc) != active_engine_listener_sig) {
                return "{\"ok\":false,\"command\":\"reload\",\"requires_restart\":true,"
                       "\"error\":\"engine or listener configuration changed; restart required\"}";
            }
            const auto apply_binding = [&](const std::string& name, nf::SessionSettings& settings) {
                ResolvedSchemaBinding binding = reload_schema.engine_default;
                if (const auto it = reload_schema.session_overrides.find(name);
                    it != reload_schema.session_overrides.end()) {
                    binding = it->second;
                }
                settings.schema = binding.descriptor;
                settings.schema_wire_hints = binding.hints;
            };
            for (auto& s : doc.initiators) apply_binding(s.name, s.settings);
            for (auto& s : doc.acceptors) apply_binding(s.name, s.settings);

            std::set<std::string> desired;
            for (const auto& s : doc.initiators) desired.insert(s.name);
            for (const auto& s : doc.acceptors) desired.insert(s.name);

            std::vector<std::string> added;
            std::vector<std::string> updated;
            std::vector<std::string> removed;
            std::vector<std::string> err_msgs;
            std::size_t unchanged = 0;

            std::vector<std::string> to_remove;
            for (const auto& [existing, _entry] : live_sessions) {
                if (!desired.contains(existing)) to_remove.push_back(existing);
            }
            for (const auto& name : to_remove) {
                const auto st = engine.remove_session(name);
                if (st.ok()) {
                    live_sessions.erase(name);
                    displayed_states.erase(name);
                    removed.push_back(name);
                } else {
                    err_msgs.push_back("remove " + name + ": " + std::string{st.message()});
                }
            }
            for (const auto& init_cfg : doc.initiators) {
                const std::string new_sig = canonical_initiator(init_cfg);
                if (const auto it = live_sessions.find(init_cfg.name); it != live_sessions.end()) {
                    if (it->second.sig == new_sig) {
                        ++unchanged;
                        continue;
                    }
                    const LiveSessionEntry old_entry = it->second;
                    const auto rm_st = engine.remove_session(init_cfg.name);
                    if (!rm_st.ok()) {
                        err_msgs.push_back("update(remove) " + init_cfg.name + ": " + std::string{rm_st.message()});
                        continue;
                    }
                    live_sessions.erase(it);
                    displayed_states.erase(init_cfg.name);
                    const auto add_st = engine.add_initiator(init_cfg);
                    if (add_st.ok()) {
                        live_sessions[init_cfg.name] = LiveSessionEntry{new_sig, init_cfg, std::nullopt};
                        updated.push_back(init_cfg.name);
                    } else {
                        const auto rb_st = restore_live_session(old_entry);
                        if (rb_st.ok()) {
                            live_sessions[init_cfg.name] = old_entry;
                            err_msgs.push_back("update(add, rolled back) " + init_cfg.name + ": " +
                                               std::string{add_st.status().message()});
                        } else {
                            err_msgs.push_back("update(add) " + init_cfg.name + ": " +
                                               std::string{add_st.status().message()} +
                                               "; rollback failed: " + std::string{rb_st.message()});
                        }
                    }
                    continue;
                }
                const auto st = engine.add_initiator(init_cfg);
                if (st.ok()) {
                    live_sessions[init_cfg.name] = LiveSessionEntry{new_sig, init_cfg, std::nullopt};
                    added.push_back(init_cfg.name);
                } else {
                    err_msgs.push_back("add " + init_cfg.name + ": " + std::string{st.status().message()});
                }
            }
            for (const auto& acc_cfg : doc.acceptors) {
                const std::string new_sig = canonical_acceptor(acc_cfg);
                if (const auto it = live_sessions.find(acc_cfg.name); it != live_sessions.end()) {
                    if (it->second.sig == new_sig) {
                        ++unchanged;
                        continue;
                    }
                    const LiveSessionEntry old_entry = it->second;
                    const auto rm_st = engine.remove_session(acc_cfg.name);
                    if (!rm_st.ok()) {
                        err_msgs.push_back("update(remove) " + acc_cfg.name + ": " + std::string{rm_st.message()});
                        continue;
                    }
                    live_sessions.erase(it);
                    displayed_states.erase(acc_cfg.name);
                    const auto add_st = engine.add_acceptor(acc_cfg);
                    if (add_st.ok()) {
                        live_sessions[acc_cfg.name] = LiveSessionEntry{new_sig, std::nullopt, acc_cfg};
                        updated.push_back(acc_cfg.name);
                    } else {
                        const auto rb_st = restore_live_session(old_entry);
                        if (rb_st.ok()) {
                            live_sessions[acc_cfg.name] = old_entry;
                            err_msgs.push_back("update(add, rolled back) " + acc_cfg.name + ": " +
                                               std::string{add_st.status().message()});
                        } else {
                            err_msgs.push_back("update(add) " + acc_cfg.name + ": " +
                                               std::string{add_st.status().message()} +
                                               "; rollback failed: " + std::string{rb_st.message()});
                        }
                    }
                    continue;
                }
                const auto st = engine.add_acceptor(acc_cfg);
                if (st.ok()) {
                    live_sessions[acc_cfg.name] = LiveSessionEntry{new_sig, std::nullopt, acc_cfg};
                    added.push_back(acc_cfg.name);
                } else {
                    err_msgs.push_back("add " + acc_cfg.name + ": " + std::string{st.status().message()});
                }
            }
            if (!added.empty() || !updated.empty()) reloaded_schemas.push_back(std::move(reload_schema));

            std::string out = std::string{"{\"ok\":"} + (err_msgs.empty() ? "true" : "false") +
                              ",\"command\":\"reload\",\"added\":[";
            for (std::size_t i = 0; i < added.size(); ++i) {
                if (i != 0) out.push_back(',');
                out += quote(added[i]);
            }
            out += "],\"updated\":[";
            for (std::size_t i = 0; i < updated.size(); ++i) {
                if (i != 0) out.push_back(',');
                out += quote(updated[i]);
            }
            out += "],\"removed\":[";
            for (std::size_t i = 0; i < removed.size(); ++i) {
                if (i != 0) out.push_back(',');
                out += quote(removed[i]);
            }
            out += "],\"unchanged\":" + std::to_string(unchanged) + ",\"errors\":[";
            for (std::size_t i = 0; i < err_msgs.size(); ++i) {
                if (i != 0) out.push_back(',');
                out += quote(err_msgs[i]);
            }
            out += "]}";
            return out;
        }
        return status_json({nf::ErrorCode::invalid_value}, "unknown control command");
    };

    std::uint64_t displayed_active = 0;
    std::uint64_t displayed_messages = 0;
    while (!done.load(std::memory_order_acquire) &&
           !ctl_stop_requested &&
           interrupted.load(std::memory_order_relaxed) == 0) {
        if (ctl_server.valid()) {
            ctl_server.poll(handle_ctl);
            if (ctl_stop_requested) break;
        }
        for (const auto& listener : configuration.listeners) {
            if (published_listeners.contains(listener.name)) continue;
            const auto endpoint = engine.listener_endpoint(listener.name);
            if (endpoint.ok()) {
                if (args.json)
                    std::cout << "{\"event\":\"listening\",\"listener\":" << quote(listener.name)
                        << ",\"host\":" << quote(endpoint.value().host) << ",\"port\":" << endpoint.value().port << "}\n";
                else
                    std::cout << "LISTENING " << listener.name << ' ' << endpoint.value().host << ':' << endpoint.value().port << '\n';
                std::cout.flush();
                published_listeners.insert(listener.name);
            }
        }
        const auto publish_state = [&](std::string_view name) {
            const auto current = engine.snapshot(name);
            if (!current.ok()) return;
            const auto& snapshot = current.value();
            const auto previous = displayed_states.find(snapshot.name);
            if (previous != displayed_states.end() && previous->second == snapshot.state) return;
            displayed_states[snapshot.name] = snapshot.state;
            constexpr std::string_view names[]{"disconnected", "awaiting_logon", "active", "logout_pending", "closed", "failed"};
            const auto state = names[static_cast<std::size_t>(snapshot.state)];
            if (args.json) std::cout << "{\"event\":\"session\",\"session\":" << quote(snapshot.name)
                << ",\"state\":" << quote(state) << ",\"generation\":" << snapshot.generation
                << ",\"next_inbound_seq\":" << snapshot.next_inbound_seq
                << ",\"next_outbound_seq\":" << snapshot.next_outbound_seq << "}\n";
            else std::cout << snapshot.name << ": " << state << " generation=" << snapshot.generation << '\n';
            std::cout.flush();
        };
        for (const auto& [name, _entry] : live_sessions) publish_state(name);
        const auto current = active.load(std::memory_order_relaxed);
        if (current != displayed_active) {
            if (args.json)
                std::cout << "{\"event\":\"active\",\"activations\":" << current << "}\n";
            else
                std::cout << "FIX session active (activations=" << current << ")\n";
            displayed_active = current;
            std::cout.flush();
        }
        const auto messages = received.load(std::memory_order_relaxed);
        if (messages != displayed_messages) {
            if (args.json) std::cout << "{\"event\":\"message\",\"business_messages\":" << messages << "}\n";
            else std::cout << "Business messages received=" << messages << '\n';
            displayed_messages = messages;
            std::cout.flush();
        }
        if (args.duration_ms != 0 &&
            std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(args.duration_ms))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ctl_server.close();
    engine.request_stop();
    owner.join();
    if (args.json)
        std::cout << "{\"event\":\"stopped\",\"code\":" << static_cast<unsigned>(status.code)
                  << ",\"activations\":" << active.load() << ",\"business_messages\":" << received.load()
                  << ",\"error_events\":" << error_count.load() << "}\n";
    else
        std::cout << "Stopped: " << status.message() << "; business messages=" << received.load() << '\n';
    const auto signal = interrupted.load(std::memory_order_relaxed);
    return signal != 0 ? 128 + signal : status.ok() ? 0 : 1;
}

template <class Policy>
int run_engine(const nf::ConfigDocument &configuration, const Arguments &args, nf::EngineConfig runtime_config) {
    if (configuration.shards > 1 || configuration.isolate_handshakes) {
        nf::ShardedEngineConfig scfg{std::move(runtime_config), configuration.shards,
                                     configuration.cpu_cores, configuration.isolate_handshakes,
                                     configuration.handshake_cpu_core};
        auto created = nf::ShardedEngine<nf::FlatSchema, Policy>::create(std::move(scfg));
        if (!created.ok()) {
            std::cerr << created.status().message() << '\n';
            return 1;
        }
        auto engine = std::move(created).value();
        return run_engine_instance(engine, configuration, args);
    }
    auto created = nf::Engine<nf::FlatSchema, Policy>::create(std::move(runtime_config));
    if (!created.ok()) {
        std::cerr << created.status().message() << '\n';
        return 1;
    }
    auto engine = std::move(created).value();
    return run_engine_instance(engine, configuration, args);
}

int run(const nf::ConfigDocument &configuration, const Arguments &args) {
    ApplicationSchema application;
    const auto checked = load_application_schema(configuration, args, application);
    if (checked != 0) return checked;
    nf::ConfigDocument effective_doc = configuration;
    auto engine_config = effective_doc.engine;
    engine_config.wire_hints = application.engine_default.hints;
    const auto apply_binding = [&](const std::string& name, nf::SessionSettings& settings) {
        ResolvedSchemaBinding binding = application.engine_default;
        if (const auto it = application.session_overrides.find(name);
            it != application.session_overrides.end()) {
            binding = it->second;
        }
        settings.schema = binding.descriptor;
        settings.schema_wire_hints = binding.hints;
    };
    for (auto& s : effective_doc.initiators) apply_binding(s.name, s.settings);
    for (auto& s : effective_doc.acceptors) apply_binding(s.name, s.settings);
    const bool queued = effective_doc.dispatch == nf::ConfigDispatch::queued_callbacks;
    return queued ? run_engine<nf::Queued>(effective_doc, args, std::move(engine_config))
                  : run_engine<nf::Inline>(effective_doc, args, std::move(engine_config));
}

int doctor(const Arguments &args) {
#if defined(NIMBLEFIX_ENABLE_XML)
    constexpr bool xml = true;
#else
    constexpr bool xml = false;
#endif
    const bool std_schemas = nf::cli_builtin::has_standard_schemas();
#if defined(NIMBLEFIX_ENABLE_BENCH)
    constexpr bool bench = true;
#else
    constexpr bool bench = false;
#endif
    if (!args.config.empty()) {
        const auto loaded = nf::load_config(args.config);
        if (!loaded.ok())
            return errors(loaded, args.json);
        ApplicationSchema schema;
        const auto checked = load_application_schema(*loaded.document, args, schema);
        if (checked != 0) return checked;
    }
    if (args.json)
        std::cout << "{\"version\":" << quote(version)
                  << ",\"tls\":" << (nf::tls_available() ? "true" : "false")
                  << ",\"io_uring\":" << (nf::io_uring_available() ? "true" : "false")
                  << ",\"tcpdirect\":" << (nf::tcpdirect_available() ? "true" : "false")
                  << ",\"xml\":" << (xml ? "true" : "false") << ",\"fix44\":" << (std_schemas ? "true" : "false")
                  << ",\"schemas\":" << (std_schemas ? "[\"fix42\",\"fix43\",\"fix44\",\"fix50sp2\"]" : "[]")
                  << ",\"benchmarks\":" << (bench ? "true" : "false")
                  << ",\"journal_format\":2,\"configuration_version\":1,\"source_api\":\"0.4.x\""
                  << ",\"confirmation\":\"appended\",\"dispatch\":[\"inline\",\"queued\"],\"io_backends\":[\"epoll\",\"busy_poll\""
                  << (nf::io_uring_available() ? ",\"io_uring\"" : "")
                  << (nf::tcpdirect_available() ? ",\"tcpdirect\"" : "")
                  << "],\"platform\":\"Linux\"}\n";
    else
        std::cout << "NimbleFIX " << version << "\nTLS: " << (nf::tls_available() ? "OpenSSL" : "not built")
                  << "\nio_uring: " << (nf::io_uring_available() ? "liburing" : "not built")
                  << "\nTCPDirect: " << (nf::tcpdirect_available() ? "libonload_zf" : "not built")
                  << "\nXML: " << (xml ? "libxml2" : "not built")
                  << "\nSchemas: " << (std_schemas ? "fix42, fix43, fix44, fix50sp2" : "not built")
                  << "\nBenchmarks: " << (bench ? "built" : "not built") << "\nDispatch: inline, queued\nStore: mmap appended, v2\n";
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    try {
        Arguments args;
        if (!parse(argc, argv, args)) {
            help();
            return 2;
        }
        if (args.help) {
            help();
            return 0;
        }
        if (args.print_version) {
            std::cout << "NimbleFIX " << version << '\n';
            return 0;
        }
        if (args.command == "bench") return benchmark(args);
        if (args.command == "init")
            return init(args);
        if (args.command == "doctor")
            return doctor(args);
        if (args.command == "schema" && args.operation == "generate")
            return generate_schema(args);
        if (args.command == "inspect")
            return args.operation == "frame" ? inspect_frame(args) : inspect_journal(args);
        if (args.command == "telemetry") return show_telemetry(args);
        if (args.command == "replay") return replay_journal(args);
        if (args.command == "query" || args.command == "tail") return query_journal(args);
        if (args.command == "ctl") return ctl_command(args);
        if (args.command == "schema") return check_schema(args);
        const auto loaded = nf::load_config(args.config);
        if (!loaded.ok())
            return errors(loaded, args.json);
        if (args.command == "validate") {
            ApplicationSchema schema;
            const auto checked = load_application_schema(*loaded.document, args, schema);
            if (checked != 0) return checked;
            if (args.json)
                std::cout << "{\"valid\":true}\n";
            else
                std::cout << "Configuration valid (offline)\n";
            return 0;
        }
        if (args.command == "run")
            return run(*loaded.document, args);
        return 2;
    } catch (const std::exception &) {
        std::cerr << "operation failed; check paths, file permissions and resource limits\n";
        return 1;
    } catch (...) {
        std::cerr << "operation failed\n";
        return 1;
    }
}
