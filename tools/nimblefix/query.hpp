#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <nimblefix/codec.hpp>
#include <nimblefix/schema.hpp>

namespace nimblefix::cli {

struct QueryOptions {
    std::filesystem::path path;
    std::string session_key;
    std::string direction{"both"}; // inbound | outbound | both
    std::uint64_t seq_from{1};
    std::uint64_t seq_to{0};       // 0 = unbounded
    std::uint32_t epoch{0};        // 0 = all epochs
    bool skip_admin{false};
    std::vector<std::string> where_expressions;
    std::uint64_t limit{0};        // 0 = unlimited
    bool follow{false};            // live tail mode
    std::uint32_t poll_ms{10};
    std::uint32_t duration_ms{0};  // 0 = run until EOF (or signal if follow)
    bool json{false};
    const SchemaDescriptor* schema{nullptr};
    WireHints wire_hints{};
    std::atomic<int>* interrupted{nullptr};
};

// Queries or live-tails a segmented .nfxj journal with optional tag/expression filtering
// and human-readable schema field/enum decoding. Returns 0 on success, non-zero on error.
[[nodiscard]] int run_journal_query(const QueryOptions& options);

} // namespace nimblefix::cli
