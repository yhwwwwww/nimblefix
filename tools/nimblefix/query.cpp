#include "query.hpp"

#include <nimblefix/decimal.hpp>
#include <nimblefix/journal.hpp>
#include <nimblefix/protocol.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace nimblefix::cli {
namespace {

std::string json_quote(std::string_view text) {
    std::string out{"\""};
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char ch : text) {
        if (ch == '"' || ch == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(ch));
        } else if (ch < 0x20 || ch >= 0x7f) {
            out.append("\\u00");
            out.push_back(hex[ch >> 4]);
            out.push_back(hex[ch & 15]);
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    out.push_back('"');
    return out;
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (const unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

struct SchemaLookup {
    const SchemaDescriptor* schema{nullptr};
    std::unordered_map<std::uint32_t, const FieldDescriptor*> by_tag;
    std::unordered_map<std::string, const FieldDescriptor*> by_lower_name;
    std::unordered_map<std::string_view, const MessageDescriptor*> msg_by_type;

    explicit SchemaLookup(const SchemaDescriptor* s) : schema(s) {
        if (s == nullptr) return;
        for (const auto& f : s->fields) {
            by_tag.emplace(f.tag, &f);
            by_lower_name.emplace(to_lower_ascii(f.name), &f);
        }
        for (const auto& m : s->messages) {
            msg_by_type.emplace(m.msg_type, &m);
        }
    }

    [[nodiscard]] const FieldDescriptor* find_field(std::uint32_t tag) const noexcept {
        const auto it = by_tag.find(tag);
        return it == by_tag.end() ? nullptr : it->second;
    }

    [[nodiscard]] const FieldDescriptor* find_field_by_name(std::string_view name) const {
        const auto it = by_lower_name.find(to_lower_ascii(name));
        return it == by_lower_name.end() ? nullptr : it->second;
    }

    [[nodiscard]] std::string_view enum_description(const FieldDescriptor* f,
                                                    std::string_view val) const noexcept {
        if (f == nullptr) return {};
        for (const auto& e : f->enum_values) {
            if (e.value == val) return e.description;
        }
        return {};
    }

    [[nodiscard]] std::string_view message_name(std::string_view msg_type) const noexcept {
        const auto it = msg_by_type.find(msg_type);
        return it == msg_by_type.end() ? std::string_view{} : it->second->name;
    }
};

// Simple recursive-descent boolean filter AST for --where expressions.
// Supports:
//   predicates: tag=val, Name==val, tag!=val, tag~=substr, tag<val, <=, >, >=, has(tag|Name), exists(tag|Name)
//   combinators: && / AND, || / OR, ! / NOT, ( ... )
struct FilterExpr {
    enum class Kind { op_and, op_or, op_not, predicate };
    enum class PredOp { eq, neq, contains, lt, lte, gt, gte, exists };

    Kind kind{Kind::predicate};
    PredOp op{PredOp::eq};
    std::uint32_t tag{0};
    std::string rhs;
    std::string rhs_lower;
    std::unique_ptr<FilterExpr> left;
    std::unique_ptr<FilterExpr> right;

    [[nodiscard]] bool eval(const FlatMessageView& msg, const SchemaLookup& lookup) const noexcept {
        switch (kind) {
        case Kind::op_and:
            return left->eval(msg, lookup) && right->eval(msg, lookup);
        case Kind::op_or:
            return left->eval(msg, lookup) || right->eval(msg, lookup);
        case Kind::op_not:
            return !left->eval(msg, lookup);
        case Kind::predicate: {
            const auto fields = msg.fields();
            bool any_present = false;
            const FieldDescriptor* fdesc = lookup.find_field(tag);
            for (const auto& fv : fields) {
                if (fv.tag != tag) continue;
                any_present = true;
                if (op == PredOp::exists) return true;
                const std::string_view v = fv.value;
                const std::string_view enum_desc = lookup.enum_description(fdesc, v);
                if (op == PredOp::eq || op == PredOp::neq) {
                    bool match = (v == rhs);
                    if (!match && !enum_desc.empty() && to_lower_ascii(enum_desc) == rhs_lower) {
                        match = true;
                    }
                    if (op == PredOp::eq && match) return true;
                    if (op == PredOp::neq && match) return false;
                } else if (op == PredOp::contains) {
                    if (v.find(rhs) != std::string_view::npos) return true;
                    if (!enum_desc.empty() &&
                        to_lower_ascii(enum_desc).find(rhs_lower) != std::string::npos) {
                        return true;
                    }
                } else {
                    const auto lhs_d = Decimal::parse(v);
                    const auto rhs_d = Decimal::parse(rhs);
                    int cmp = 0;
                    if (lhs_d.ok() && rhs_d.ok()) {
                        cmp = compare_decimal(lhs_d.value(), rhs_d.value());
                    } else {
                        cmp = v.compare(rhs);
                    }
                    if ((op == PredOp::lt && cmp < 0) ||
                        (op == PredOp::lte && cmp <= 0) ||
                        (op == PredOp::gt && cmp > 0) ||
                        (op == PredOp::gte && cmp >= 0)) {
                        return true;
                    }
                }
            }
            if (op == PredOp::neq) return any_present; // Tag present and none equalled rhs.
            return false;
        }
        }
        return false;
    }

private:
    [[nodiscard]] static int compare_decimal(Decimal a, Decimal b) noexcept {
        // Normalize to common scale using 128-bit integer scaling.
        __int128 ma = a.coefficient();
        __int128 mb = b.coefficient();
        std::uint8_t sa = a.scale();
        std::uint8_t sb = b.scale();
        while (sa < sb && sa < 18) { ma *= 10; ++sa; }
        while (sb < sa && sb < 18) { mb *= 10; ++sb; }
        return (ma < mb) ? -1 : (ma > mb ? 1 : 0);
    }
};

class ExprParser {
public:
    ExprParser(std::string_view input, const SchemaLookup& lookup)
        : s_(input), lookup_(lookup) {}

    [[nodiscard]] std::unique_ptr<FilterExpr> parse(std::string& err) {
        auto root = parse_or(err);
        if (!root) return nullptr;
        skip_ws();
        if (pos_ != s_.size()) {
            err = "unexpected trailing characters in --where expression near: " +
                  std::string{s_.substr(pos_)};
            return nullptr;
        }
        return root;
    }

private:
    void skip_ws() noexcept {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool consume_word(std::string_view word) noexcept {
        skip_ws();
        if (pos_ + word.size() > s_.size()) return false;
        for (std::size_t i = 0; i < word.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(s_[pos_ + i])) !=
                std::tolower(static_cast<unsigned char>(word[i]))) {
                return false;
            }
        }
        if (pos_ + word.size() < s_.size()) {
            const unsigned char next = static_cast<unsigned char>(s_[pos_ + word.size()]);
            if (std::isalnum(next) || next == '_') return false;
        }
        pos_ += word.size();
        return true;
    }

    bool consume_lit(std::string_view lit) noexcept {
        skip_ws();
        if (s_.substr(pos_).starts_with(lit)) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    std::unique_ptr<FilterExpr> parse_or(std::string& err) {
        auto lhs = parse_and(err);
        if (!lhs) return nullptr;
        while (consume_lit("||") || consume_word("or")) {
            auto rhs = parse_and(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<FilterExpr>();
            node->kind = FilterExpr::Kind::op_or;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<FilterExpr> parse_and(std::string& err) {
        auto lhs = parse_not(err);
        if (!lhs) return nullptr;
        while (consume_lit("&&") || consume_word("and")) {
            auto rhs = parse_not(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<FilterExpr>();
            node->kind = FilterExpr::Kind::op_and;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<FilterExpr> parse_not(std::string& err) {
        skip_ws();
        if ((pos_ < s_.size() && s_[pos_] == '!' && (pos_ + 1 >= s_.size() || s_[pos_ + 1] != '=')) ||
            consume_word("not")) {
            if (pos_ < s_.size() && s_[pos_] == '!') ++pos_;
            auto sub = parse_not(err);
            if (!sub) return nullptr;
            auto node = std::make_unique<FilterExpr>();
            node->kind = FilterExpr::Kind::op_not;
            node->left = std::move(sub);
            return node;
        }
        return parse_primary(err);
    }

    bool resolve_tag_token(std::string_view token, std::uint32_t& out_tag, std::string& err) const {
        if (token.empty()) {
            err = "empty tag/field name in --where expression";
            return false;
        }
        std::uint32_t num = 0;
        const auto res = std::from_chars(token.data(), token.data() + token.size(), num);
        if (res.ec == std::errc{} && res.ptr == token.data() + token.size() && num != 0) {
            out_tag = num;
            return true;
        }
        if (const auto* f = lookup_.find_field_by_name(token)) {
            out_tag = f->tag;
            return true;
        }
        // Built-in fallback for common FIX header/order tags even when --schema none.
        const std::string low = to_lower_ascii(token);
        if (low == "beginstring") { out_tag = tag::begin_string; return true; }
        if (low == "msgtype") { out_tag = tag::msg_type; return true; }
        if (low == "msgseqnum") { out_tag = tag::msg_seq_num; return true; }
        if (low == "sendercompid") { out_tag = tag::sender_comp_id; return true; }
        if (low == "targetcompid") { out_tag = tag::target_comp_id; return true; }
        if (low == "sendingtime") { out_tag = tag::sending_time; return true; }
        if (low == "clordid") { out_tag = 11; return true; }
        if (low == "orderid") { out_tag = 37; return true; }
        if (low == "orderqty") { out_tag = 38; return true; }
        if (low == "ordstatus") { out_tag = 39; return true; }
        if (low == "ordtype") { out_tag = 40; return true; }
        if (low == "price") { out_tag = 44; return true; }
        if (low == "side") { out_tag = 54; return true; }
        if (low == "symbol") { out_tag = 55; return true; }
        if (low == "text") { out_tag = tag::text; return true; }
        if (low == "exectype") { out_tag = 150; return true; }
        err = "unknown field name '" + std::string{token} + "' (pass --schema fix44 or numeric tag)";
        return false;
    }

    std::string parse_value_token(std::string& err) {
        skip_ws();
        if (pos_ >= s_.size()) {
            err = "expected value in --where expression";
            return {};
        }
        if (s_[pos_] == '"' || s_[pos_] == '\'') {
            const char quote_ch = s_[pos_++];
            std::string val;
            while (pos_ < s_.size() && s_[pos_] != quote_ch) {
                if (s_[pos_] == '\\' && pos_ + 1 < s_.size()) ++pos_;
                val.push_back(s_[pos_++]);
            }
            if (pos_ >= s_.size()) {
                err = "unterminated quoted string in --where expression";
                return {};
            }
            ++pos_;
            return val;
        }
        const std::size_t start = pos_;
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (std::isspace(static_cast<unsigned char>(c)) || c == ')' || c == '(' ||
                c == '&' || c == '|') break;
            ++pos_;
        }
        return std::string{s_.substr(start, pos_ - start)};
    }

    std::unique_ptr<FilterExpr> parse_primary(std::string& err) {
        skip_ws();
        if (consume_lit("(")) {
            auto inner = parse_or(err);
            if (!inner) return nullptr;
            if (!consume_lit(")")) {
                err = "missing closing ')' in --where expression";
                return nullptr;
            }
            return inner;
        }
        if (consume_word("has") || consume_word("exists")) {
            if (!consume_lit("(")) {
                err = "expected '(' after has/exists";
                return nullptr;
            }
            skip_ws();
            const std::size_t start = pos_;
            while (pos_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[pos_])) || s_[pos_] == '_')) ++pos_;
            const std::string_view ident = s_.substr(start, pos_ - start);
            if (!consume_lit(")")) {
                err = "expected ')' after has/exists argument";
                return nullptr;
            }
            auto node = std::make_unique<FilterExpr>();
            node->kind = FilterExpr::Kind::predicate;
            node->op = FilterExpr::PredOp::exists;
            if (!resolve_tag_token(ident, node->tag, err)) return nullptr;
            return node;
        }

        const std::size_t id_start = pos_;
        while (pos_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[pos_])) || s_[pos_] == '_')) ++pos_;
        const std::string_view lhs_ident = s_.substr(id_start, pos_ - id_start);
        auto node = std::make_unique<FilterExpr>();
        node->kind = FilterExpr::Kind::predicate;
        if (!resolve_tag_token(lhs_ident, node->tag, err)) return nullptr;

        skip_ws();
        if (consume_lit("==")) node->op = FilterExpr::PredOp::eq;
        else if (consume_lit("!=")) node->op = FilterExpr::PredOp::neq;
        else if (consume_lit("~=")) node->op = FilterExpr::PredOp::contains;
        else if (consume_lit("<=")) node->op = FilterExpr::PredOp::lte;
        else if (consume_lit(">=")) node->op = FilterExpr::PredOp::gte;
        else if (consume_lit("<")) node->op = FilterExpr::PredOp::lt;
        else if (consume_lit(">")) node->op = FilterExpr::PredOp::gt;
        else if (consume_lit("=")) node->op = FilterExpr::PredOp::eq;
        else {
            err = "expected comparison operator (=, ==, !=, ~=, <, <=, >, >=) after '" +
                  std::string{lhs_ident} + "'";
            return nullptr;
        }

        node->rhs = parse_value_token(err);
        if (!err.empty()) return nullptr;
        node->rhs_lower = to_lower_ascii(node->rhs);
        return node;
    }

    std::string_view s_;
    std::size_t pos_{0};
    const SchemaLookup& lookup_;
};

void print_record_human(const JournalRecord& rec, const FlatMessageView& msg,
                        const SchemaLookup& lookup) {
    const std::string_view dir = rec.kind == RecordKind::inbound ? "IN " : "OUT";
    const auto mt = msg.find_unique(tag::msg_type);
    const std::string_view mtype = mt.ok() ? mt.value().value : std::string_view{};
    const std::string_view mname = lookup.message_name(mtype);

    std::cout << '[' << dir << " ep=" << rec.epoch << " seq=" << rec.seq << "] ";
    if (!mname.empty()) {
        std::cout << mname << '(' << mtype << ')';
    } else {
        std::cout << "35=" << mtype;
    }
    for (const auto& f : msg.fields()) {
        if (f.tag == tag::begin_string || f.tag == tag::body_length ||
            f.tag == tag::msg_type || f.tag == tag::check_sum) {
            continue;
        }
        const auto* desc = lookup.find_field(f.tag);
        const std::string_view edesc = lookup.enum_description(desc, f.value);
        std::cout << " | ";
        if (desc != nullptr && !desc->name.empty()) {
            std::cout << desc->name << '(' << f.tag << ")=" << f.value;
        } else {
            std::cout << f.tag << '=' << f.value;
        }
        if (!edesc.empty()) {
            std::cout << '(' << edesc << ')';
        }
    }
    std::cout << '\n';
}

void print_record_json(const JournalRecord& rec, const FlatMessageView& msg,
                       const SchemaLookup& lookup) {
    const auto mt = msg.find_unique(tag::msg_type);
    const std::string_view mtype = mt.ok() ? mt.value().value : std::string_view{};
    const std::string_view mname = lookup.message_name(mtype);
    std::cout << "{\"direction\":"
              << (rec.kind == RecordKind::inbound ? "\"inbound\"" : "\"outbound\"")
              << ",\"epoch\":" << rec.epoch
              << ",\"seq\":" << rec.seq
              << ",\"msg_type\":" << json_quote(mtype);
    if (!mname.empty()) std::cout << ",\"msg_name\":" << json_quote(mname);
    std::cout << ",\"fields\":[";
    bool first = true;
    for (const auto& f : msg.fields()) {
        if (!first) std::cout << ',';
        first = false;
        const auto* desc = lookup.find_field(f.tag);
        const std::string_view edesc = lookup.enum_description(desc, f.value);
        std::cout << "{\"tag\":" << f.tag;
        if (desc != nullptr && !desc->name.empty()) std::cout << ",\"name\":" << json_quote(desc->name);
        std::cout << ",\"value\":" << json_quote(f.value);
        if (!edesc.empty()) std::cout << ",\"enum\":" << json_quote(edesc);
        std::cout << '}';
    }
    std::cout << "]}\n";
}

} // namespace

int run_journal_query(const QueryOptions& options) {
    if (options.path.empty()) {
        std::cerr << "query requires --path\n";
        return 2;
    }
    if (options.direction != "inbound" && options.direction != "outbound" && options.direction != "both") {
        std::cerr << "invalid --direction (expected inbound, outbound or both)\n";
        return 2;
    }

    const SchemaLookup lookup(options.schema);
    std::vector<std::unique_ptr<FilterExpr>> filters;
    filters.reserve(options.where_expressions.size());
    for (const auto& expr_text : options.where_expressions) {
        std::string parse_err;
        ExprParser parser(expr_text, lookup);
        auto parsed = parser.parse(parse_err);
        if (!parsed) {
            std::cerr << parse_err << '\n';
            return 2;
        }
        filters.push_back(std::move(parsed));
    }

    JournalTailerConfig tcfg{};
    const std::string abs_path = std::filesystem::absolute(options.path).string();
    tcfg.path = abs_path;
    tcfg.session_key = options.session_key;
    auto opened = JournalTailer::open(tcfg);
    if (!opened.ok()) {
        std::cerr << "failed to open journal: " << opened.status().message() << '\n';
        return 1;
    }
    auto tailer = std::move(opened).value();

    std::vector<FieldView> field_scratch(2048);
    std::uint64_t matched_count = 0;
    const auto start_tp = std::chrono::steady_clock::now();

    for (;;) {
        if (options.interrupted != nullptr &&
            options.interrupted->load(std::memory_order_relaxed) != 0) {
            break;
        }
        if (options.duration_ms != 0 &&
            std::chrono::steady_clock::now() - start_tp >= std::chrono::milliseconds(options.duration_ms)) {
            break;
        }
        JournalRecord rec{};
        const Status st = tailer.next(rec);
        if (st.code == ErrorCode::need_more) {
            if (!options.follow) break;
            std::cout.flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max<std::uint32_t>(1U, options.poll_ms)));
            continue;
        }
        if (!st.ok()) {
            std::cerr << "journal read error: " << st.message() << '\n';
            return 1;
        }
        if (rec.kind != RecordKind::inbound && rec.kind != RecordKind::outbound) continue;
        if (options.direction == "inbound" && rec.kind != RecordKind::inbound) continue;
        if (options.direction == "outbound" && rec.kind != RecordKind::outbound) continue;
        if (options.epoch != 0 && rec.epoch != options.epoch) continue;
        if (rec.seq < options.seq_from) continue;
        if (options.seq_to != 0 && rec.seq > options.seq_to) continue;

        FrameView frame{};
        const auto inspected = inspect_frame(rec.payload, frame, options.wire_hints,
            CodecLimits{default_max_frame_bytes, false});
        if (!inspected.ok()) continue;

        const std::size_t needed = (rec.payload.size() / 4U) + 32U;
        if (field_scratch.size() < needed) field_scratch.resize(needed);
        FlatMessageView flat{};
        if (!parse_flat(frame, field_scratch, flat, options.wire_hints,
                        CodecLimits{default_max_frame_bytes, false}).ok()) {
            continue;
        }

        if (options.skip_admin) {
            const auto mt = flat.find_unique(tag::msg_type);
            if (mt.ok() && msg_type::is_session_admin(mt.value().value)) {
                continue;
            }
        }

        bool pass = true;
        for (const auto& f : filters) {
            if (!f->eval(flat, lookup)) {
                pass = false;
                break;
            }
        }
        if (!pass) continue;

        if (options.json) print_record_json(rec, flat, lookup);
        else print_record_human(rec, flat, lookup);
        if (options.follow) std::cout.flush();

        ++matched_count;
        if (options.limit != 0 && matched_count >= options.limit) break;
    }
    return 0;
}

} // namespace nimblefix::cli
