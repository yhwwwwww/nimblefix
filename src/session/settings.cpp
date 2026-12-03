#include <nimblefix/settings.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace nimblefix {
namespace {

constexpr std::int64_t kSecondsPerDay = 86'400;
constexpr std::int64_t kSecondsPerWeek = 7 * kSecondsPerDay;

[[nodiscard]] constexpr std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
    const std::int64_t q = a / b;
    const std::int64_t r = a % b;
    return (r != 0 && ((r < 0) != (b < 0))) ? (q - 1) : q;
}

[[nodiscard]] constexpr bool is_leap_year(int year) noexcept {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

[[nodiscard]] constexpr int days_in_month(int year, int month) noexcept {
    constexpr std::array<int, 12> kDays{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 30;
    return (month == 2 && is_leap_year(year)) ? 29 : kDays[static_cast<std::size_t>(month - 1)];
}

// Civil date (proleptic Gregorian) <-> days since 1970-01-01 (Howard Hinnant algorithm).
[[nodiscard]] constexpr std::int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept {
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153U * (m + (m > 2 ? static_cast<unsigned>(-3) : 9U)) + 2U) / 5U + d - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

[[nodiscard]] constexpr int year_from_days(std::int64_t z) noexcept {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::uint64_t doe = static_cast<std::uint64_t>(z - era * 146097);
    const std::uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
    const std::uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::uint64_t mp = (5 * doy + 2) / 153;
    const std::uint64_t m = mp < 10 ? mp + 3 : mp - 9;
    return static_cast<int>(y + (m <= 2 ? 1 : 0));
}

[[nodiscard]] constexpr int weekday_from_days(std::int64_t days_since_epoch) noexcept {
    const std::int64_t w = (days_since_epoch + 4) % 7;
    return static_cast<int>(w < 0 ? w + 7 : w);
}

struct PosixTzRule {
    enum class Kind : std::uint8_t { none, month_week_day, julian_no_leap, julian_zero };
    Kind kind{Kind::none};
    int month{1};
    int week{1};
    int day{0};
    std::int32_t time_sec{7200}; // Default 02:00:00 local time.
};

struct PosixTzFooter {
    bool valid{false};
    std::int32_t std_offset{0}; // Seconds east of UTC.
    bool has_dst{false};
    std::int32_t dst_offset{0};
    PosixTzRule start{};
    PosixTzRule end{};

    [[nodiscard]] std::int64_t rule_utc_seconds(int year, const PosixTzRule& rule,
                                                std::int32_t pre_offset) const noexcept {
        std::int64_t day_num = 0;
        if (rule.kind == PosixTzRule::Kind::month_week_day) {
            const std::int64_t first = days_from_civil(year, static_cast<unsigned>(rule.month), 1);
            const int first_wday = weekday_from_days(first);
            const int delta = (rule.day - first_wday + 7) % 7;
            int dom = 1 + delta + (rule.week - 1) * 7;
            const int dim = days_in_month(year, rule.month);
            while (dom > dim) dom -= 7;
            day_num = first + (dom - 1);
        } else if (rule.kind == PosixTzRule::Kind::julian_zero) {
            day_num = days_from_civil(year, 1, 1) + rule.day;
        } else if (rule.kind == PosixTzRule::Kind::julian_no_leap) {
            int offset = rule.day - 1;
            if (is_leap_year(year) && rule.day >= 60) ++offset;
            day_num = days_from_civil(year, 1, 1) + offset;
        } else {
            return 0;
        }
        return day_num * kSecondsPerDay + rule.time_sec - pre_offset;
    }

    [[nodiscard]] std::int32_t offset_at(std::int64_t utc_sec) const noexcept {
        if (!has_dst || start.kind == PosixTzRule::Kind::none || end.kind == PosixTzRule::Kind::none) {
            return std_offset;
        }
        const int year = year_from_days(floor_div(utc_sec, kSecondsPerDay));
        const std::int64_t dst_start = rule_utc_seconds(year, start, std_offset);
        const std::int64_t dst_end = rule_utc_seconds(year, end, dst_offset);
        if (dst_start < dst_end) {
            return (utc_sec >= dst_start && utc_sec < dst_end) ? dst_offset : std_offset;
        }
        // Southern hemisphere (DST spans across New Year).
        return (utc_sec >= dst_start || utc_sec < dst_end) ? dst_offset : std_offset;
    }
};

[[nodiscard]] bool parse_tz_abbr(std::string_view s, std::size_t& pos) noexcept {
    if (pos >= s.size()) return false;
    if (s[pos] == '<') {
        ++pos;
        const std::size_t start = pos;
        while (pos < s.size() && s[pos] != '>') ++pos;
        if (pos >= s.size() || pos == start) return false;
        ++pos;
        return true;
    }
    const std::size_t start = pos;
    while (pos < s.size() &&
           ((s[pos] >= 'A' && s[pos] <= 'Z') || (s[pos] >= 'a' && s[pos] <= 'z'))) {
        ++pos;
    }
    return pos > start;
}

[[nodiscard]] bool parse_uint_digits(std::string_view s, std::size_t& pos, int& out) noexcept {
    if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
    int val = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        if (val > 100'000) return false;
        val = val * 10 + (s[pos] - '0');
        ++pos;
    }
    out = val;
    return true;
}

[[nodiscard]] bool parse_hms(std::string_view s, std::size_t& pos, std::int32_t& out_sec,
                             bool allow_negative) noexcept {
    int sign = 1;
    if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
        if (s[pos] == '-') {
            if (!allow_negative) return false;
            sign = -1;
        }
        ++pos;
    }
    int h = 0, m = 0, sec = 0;
    if (!parse_uint_digits(s, pos, h)) return false;
    if (pos < s.size() && s[pos] == ':') {
        ++pos;
        if (!parse_uint_digits(s, pos, m) || m > 59) return false;
        if (pos < s.size() && s[pos] == ':') {
            ++pos;
            if (!parse_uint_digits(s, pos, sec) || sec > 59) return false;
        }
    }
    out_sec = sign * (h * 3600 + m * 60 + sec);
    return true;
}

[[nodiscard]] bool parse_posix_rule(std::string_view s, std::size_t& pos, PosixTzRule& rule) noexcept {
    if (pos >= s.size()) return false;
    if (s[pos] == 'M') {
        ++pos;
        int m = 0, w = 0, d = 0;
        if (!parse_uint_digits(s, pos, m) || m < 1 || m > 12) return false;
        if (pos >= s.size() || s[pos++] != '.') return false;
        if (!parse_uint_digits(s, pos, w) || w < 1 || w > 5) return false;
        if (pos >= s.size() || s[pos++] != '.') return false;
        if (!parse_uint_digits(s, pos, d) || d < 0 || d > 6) return false;
        rule.kind = PosixTzRule::Kind::month_week_day;
        rule.month = m;
        rule.week = w;
        rule.day = d;
    } else if (s[pos] == 'J') {
        ++pos;
        int d = 0;
        if (!parse_uint_digits(s, pos, d) || d < 1 || d > 365) return false;
        rule.kind = PosixTzRule::Kind::julian_no_leap;
        rule.day = d;
    } else {
        int d = 0;
        if (!parse_uint_digits(s, pos, d) || d < 0 || d > 365) return false;
        rule.kind = PosixTzRule::Kind::julian_zero;
        rule.day = d;
    }
    rule.time_sec = 7200;
    if (pos < s.size() && s[pos] == '/') {
        ++pos;
        if (!parse_hms(s, pos, rule.time_sec, true)) return false;
    }
    return true;
}

[[nodiscard]] PosixTzFooter parse_posix_tz_footer(std::string_view s) noexcept {
    PosixTzFooter f{};
    std::size_t pos = 0;
    if (!parse_tz_abbr(s, pos)) return f;
    std::int32_t posix_std = 0;
    if (!parse_hms(s, pos, posix_std, true)) return f;
    // POSIX offset is west of UTC; negate to convert to east of UTC.
    f.std_offset = -posix_std;
    f.dst_offset = f.std_offset + 3600;
    if (pos == s.size()) {
        f.valid = true;
        return f;
    }
    if (!parse_tz_abbr(s, pos)) return f;
    f.has_dst = true;
    if (pos < s.size() && s[pos] != ',') {
        std::int32_t posix_dst = 0;
        if (!parse_hms(s, pos, posix_dst, true)) return f;
        f.dst_offset = -posix_dst;
    }
    if (pos < s.size() && s[pos] == ',') {
        ++pos;
        if (!parse_posix_rule(s, pos, f.start)) return f;
        if (pos >= s.size() || s[pos++] != ',') return f;
        if (!parse_posix_rule(s, pos, f.end)) return f;
    }
    if (pos != s.size()) return f;
    f.valid = true;
    return f;
}

struct TzifZone {
    bool is_utc{false};
    std::int32_t initial_offset{0};
    std::vector<std::int64_t> transitions;
    std::vector<std::int32_t> transition_offsets;
    PosixTzFooter footer{};

    [[nodiscard]] std::int32_t offset_at(std::int64_t utc_sec) const noexcept {
        if (is_utc) return 0;
        if (transitions.empty()) {
            return footer.valid ? footer.offset_at(utc_sec) : initial_offset;
        }
        if (utc_sec < transitions.front()) return initial_offset;
        if (utc_sec >= transitions.back() && footer.valid) {
            return footer.offset_at(utc_sec);
        }
        const auto it = std::upper_bound(transitions.begin(), transitions.end(), utc_sec);
        const std::size_t idx = static_cast<std::size_t>(it - transitions.begin()) - 1U;
        return transition_offsets[idx];
    }

    [[nodiscard]] std::int64_t local_to_utc(std::int64_t local_sec) const noexcept {
        if (is_utc) return local_sec;
        const std::int64_t u0 = local_sec - offset_at(local_sec);
        return local_sec - offset_at(u0);
    }
};

[[nodiscard]] std::uint32_t read_be32(const unsigned char* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24U) |
           (static_cast<std::uint32_t>(p[1]) << 16U) |
           (static_cast<std::uint32_t>(p[2]) << 8U) |
           static_cast<std::uint32_t>(p[3]);
}

[[nodiscard]] std::int64_t read_be64(const unsigned char* p) noexcept {
    const std::uint64_t hi = read_be32(p);
    const std::uint64_t lo = read_be32(p + 4);
    return static_cast<std::int64_t>((hi << 32U) | lo);
}

[[nodiscard]] bool valid_iana_zone_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128) return false;
    if (name.front() == '/' || name.back() == '/' || name.find("..") != std::string_view::npos)
        return false;
    for (const char ch : name) {
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '/' || ch == '_' ||
                        ch == '-' || ch == '+' || ch == '.';
        if (!ok) return false;
    }
    return true;
}

[[nodiscard]] std::shared_ptr<const TzifZone> parse_tzif_bytes(const std::vector<unsigned char>& data) noexcept {
    auto parse_block = [&](std::size_t offset, bool is_64bit, std::size_t& next_offset,
                           TzifZone& out) -> bool {
        if (offset + 44 > data.size()) return false;
        if (std::memcmp(data.data() + offset, "TZif", 4) != 0) return false;
        const std::uint32_t isutcnt = read_be32(data.data() + offset + 20);
        const std::uint32_t isstdcnt = read_be32(data.data() + offset + 24);
        const std::uint32_t leapcnt = read_be32(data.data() + offset + 28);
        const std::uint32_t timecnt = read_be32(data.data() + offset + 32);
        const std::uint32_t typecnt = read_be32(data.data() + offset + 36);
        const std::uint32_t charcnt = read_be32(data.data() + offset + 40);
        if (typecnt == 0 || timecnt > 100'000 || typecnt > 1024 || leapcnt > 4096) return false;

        const std::size_t tsize = is_64bit ? 8U : 4U;
        const std::size_t lsize = is_64bit ? 12U : 8U;
        const std::size_t body =
            static_cast<std::size_t>(timecnt) * (tsize + 1U) +
            static_cast<std::size_t>(typecnt) * 6U +
            static_cast<std::size_t>(charcnt) +
            static_cast<std::size_t>(leapcnt) * lsize +
            static_cast<std::size_t>(isstdcnt) +
            static_cast<std::size_t>(isutcnt);
        if (offset + 44 + body > data.size()) return false;
        next_offset = offset + 44 + body;

        const unsigned char* cur = data.data() + offset + 44;
        const unsigned char* trans_ptr = cur;
        const unsigned char* type_idx_ptr = trans_ptr + static_cast<std::size_t>(timecnt) * tsize;
        const unsigned char* ttinfo_ptr = type_idx_ptr + timecnt;

        std::vector<std::int32_t> type_offsets(typecnt);
        std::vector<bool> type_isdst(typecnt);
        for (std::uint32_t i = 0; i < typecnt; ++i) {
            type_offsets[i] = static_cast<std::int32_t>(read_be32(ttinfo_ptr + i * 6U));
            type_isdst[i] = ttinfo_ptr[i * 6U + 4U] != 0;
        }
        out.initial_offset = type_offsets[0];
        for (std::uint32_t i = 0; i < typecnt; ++i) {
            if (!type_isdst[i]) {
                out.initial_offset = type_offsets[i];
                break;
            }
        }
        out.transitions.resize(timecnt);
        out.transition_offsets.resize(timecnt);
        for (std::uint32_t i = 0; i < timecnt; ++i) {
            out.transitions[i] = is_64bit
                ? read_be64(trans_ptr + static_cast<std::size_t>(i) * 8U)
                : static_cast<std::int64_t>(static_cast<std::int32_t>(
                      read_be32(trans_ptr + static_cast<std::size_t>(i) * 4U)));
            const std::uint8_t idx = type_idx_ptr[i];
            if (idx >= typecnt) return false;
            out.transition_offsets[i] = type_offsets[idx];
        }
        return true;
    };

    try {
        if (data.size() < 44 || std::memcmp(data.data(), "TZif", 4) != 0) return nullptr;
        const unsigned char version = data[4];
        auto zone = std::make_shared<TzifZone>();
        std::size_t next = 0;
        if (!parse_block(0, false, next, *zone)) return nullptr;
        if (version >= '2' && next < data.size()) {
            std::size_t after_v2 = 0;
            TzifZone v2{};
            if (!parse_block(next, true, after_v2, v2)) return nullptr;
            *zone = std::move(v2);
            if (after_v2 + 2 <= data.size() && data[after_v2] == '\n') {
                std::size_t end_nl = after_v2 + 1;
                while (end_nl < data.size() && data[end_nl] != '\n') ++end_nl;
                if (end_nl > after_v2 + 1) {
                    const std::string_view footer_sv{
                        reinterpret_cast<const char*>(data.data() + after_v2 + 1),
                        end_nl - (after_v2 + 1)};
                    zone->footer = parse_posix_tz_footer(footer_sv);
                }
            }
        }
        return zone;
    } catch (...) {
        return nullptr;
    }
}

[[nodiscard]] std::shared_ptr<const TzifZone> load_iana_zone(std::string_view tz_name) noexcept {
    static const std::shared_ptr<const TzifZone> kUtcZone = [] {
        auto z = std::make_shared<TzifZone>();
        z->is_utc = true;
        return z;
    }();
    if (tz_name.empty() || tz_name == "UTC" || tz_name == "Etc/UTC" || tz_name == "GMT") {
        return kUtcZone;
    }
    if (!valid_iana_zone_name(tz_name)) return nullptr;

    static std::mutex cache_mu;
    static std::map<std::string, std::shared_ptr<const TzifZone>, std::less<>> cache;

    try {
        {
            std::lock_guard lock(cache_mu);
            if (const auto it = cache.find(tz_name); it != cache.end()) return it->second;
        }
        const std::string key{tz_name};
        const char* tzdir = std::getenv("TZDIR");
        const std::string base = (tzdir != nullptr && tzdir[0] != '\0')
            ? std::string{tzdir} : std::string{"/usr/share/zoneinfo"};
        std::ifstream file(base + "/" + key, std::ios::binary);
        if (!file) return nullptr;
        file.seekg(0, std::ios::end);
        const auto size = file.tellg();
        if (size < 44 || size > 1024 * 1024) return nullptr;
        file.seekg(0, std::ios::beg);
        std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
        if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) return nullptr;
        auto parsed = parse_tzif_bytes(bytes);
        if (!parsed) return nullptr;
        {
            std::lock_guard lock(cache_mu);
            if (cache.size() < 256) cache.emplace(key, parsed);
        }
        return parsed;
    } catch (...) {
        return nullptr;
    }
}

[[nodiscard]] bool match_window_local(const ScheduleWindow& win,
                                      std::int64_t local_sec,
                                      std::int64_t& out_local_start) noexcept {
    const std::int64_t local_day = floor_div(local_sec, kSecondsPerDay);
    const std::int64_t sec_of_day = local_sec - local_day * kSecondsPerDay;
    const int local_wday = weekday_from_days(local_day);

    if (win.is_weekly()) {
        const std::int64_t week_sec = static_cast<std::int64_t>(local_wday) * kSecondsPerDay + sec_of_day;
        const std::int64_t w_start = static_cast<std::int64_t>(win.start_weekday) * kSecondsPerDay + win.start_second;
        const std::int64_t w_end = (static_cast<std::int64_t>(win.end_weekday) * kSecondsPerDay + win.end_second) % kSecondsPerWeek;
        const std::int64_t dur = (w_end - w_start + kSecondsPerWeek) % kSecondsPerWeek;
        if (dur == 0) return false;
        const std::int64_t since_start = (week_sec - w_start + kSecondsPerWeek) % kSecondsPerWeek;
        if (since_start >= dur) return false;
        out_local_start = local_sec - since_start;
        return true;
    }

    const auto allowed = [&win](int day_index) noexcept {
        return (win.weekdays & static_cast<std::uint8_t>(1U << day_index)) != 0;
    };
    if (win.start_second < win.end_second) {
        if (!allowed(local_wday) || sec_of_day < win.start_second || sec_of_day >= win.end_second)
            return false;
        out_local_start = local_day * kSecondsPerDay + win.start_second;
        return true;
    }
    if (sec_of_day >= win.start_second) {
        if (!allowed(local_wday)) return false;
        out_local_start = local_day * kSecondsPerDay + win.start_second;
        return true;
    }
    if (sec_of_day < win.end_second && allowed((local_wday + 6) % 7)) {
        out_local_start = (local_day - 1) * kSecondsPerDay + win.start_second;
        return true;
    }
    return false;
}

struct LocalInterval {
    std::int64_t start{};
    std::int64_t end{};
};

template <std::size_t InlineCap>
struct SmallIntervalBuf {
    std::array<LocalInterval, InlineCap> inline_buf{};
    std::size_t inline_count{0};
    std::vector<LocalInterval> heap_buf{};
    bool spilled{false};

    void push_back(LocalInterval iv) {
        if (!spilled) {
            if (inline_count < InlineCap) {
                inline_buf[inline_count++] = iv;
                return;
            }
            heap_buf.reserve(InlineCap * 2);
            heap_buf.assign(inline_buf.data(), inline_buf.data() + inline_count);
            spilled = true;
        }
        heap_buf.push_back(iv);
    }

    [[nodiscard]] LocalInterval* data() noexcept { return spilled ? heap_buf.data() : inline_buf.data(); }
    [[nodiscard]] const LocalInterval* data() const noexcept { return spilled ? heap_buf.data() : inline_buf.data(); }
    [[nodiscard]] std::size_t size() const noexcept { return spilled ? heap_buf.size() : inline_count; }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] LocalInterval& operator[](std::size_t i) noexcept { return data()[i]; }
    [[nodiscard]] const LocalInterval& operator[](std::size_t i) const noexcept { return data()[i]; }
    void resize(std::size_t n) noexcept {
        if (spilled) heap_buf.resize(n);
        else inline_count = n;
    }
};

template <std::size_t InlineCap>
void merge_local_intervals(SmallIntervalBuf<InlineCap>& intervals) noexcept {
    const std::size_t n = intervals.size();
    if (n <= 1) return;
    LocalInterval* ptr = intervals.data();
    std::sort(ptr, ptr + n, [](const LocalInterval& a, const LocalInterval& b) {
        return a.start < b.start || (a.start == b.start && a.end < b.end);
    });
    std::size_t out = 0;
    for (std::size_t i = 1; i < n; ++i) {
        if (ptr[i].start <= ptr[out].end) {
            if (ptr[i].end > ptr[out].end) ptr[out].end = ptr[i].end;
        } else {
            ptr[++out] = ptr[i];
        }
    }
    intervals.resize(out + 1);
}

// Resolves the deterministic cycle origin in [0, period) for a chained group:
// anchored at the start of the merged periodic interval containing `first_declared_start`
// (wrapping cleanly across 0/period when contiguous segments abut the calendar boundary).
template <std::size_t InlineCap>
[[nodiscard]] std::int64_t find_declared_cycle_origin(SmallIntervalBuf<InlineCap>& unit_intervals,
                                                      std::int64_t period,
                                                      std::int64_t first_declared_start) noexcept {
    merge_local_intervals(unit_intervals);
    if (unit_intervals.empty()) return 0;
    const std::size_t n = unit_intervals.size();
    if (n == 1 && unit_intervals[0].start <= 0 && unit_intervals[0].end >= period) {
        return 0;
    }
    const std::int64_t norm_first = ((first_declared_start % period) + period) % period;
    // If touching/overlapping segments wrap continuously across 0/period, treat
    // [back.start, period + front.end) as one merged interval starting at back.start.
    if (n >= 2 && unit_intervals[0].start == 0 && unit_intervals[n - 1].end == period) {
        if (norm_first < unit_intervals[0].end || norm_first >= unit_intervals[n - 1].start) {
            return unit_intervals[n - 1].start % period;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (norm_first >= unit_intervals[i].start && norm_first < unit_intervals[i].end) {
            return unit_intervals[i].start % period;
        }
    }
    return norm_first;
}

[[nodiscard]] std::int64_t canonicalize_chained_local_start(
    const std::vector<ScheduleWindow>& windows,
    std::uint16_t group,
    bool group_has_weekly,
    std::int64_t local_sec,
    std::int64_t fallback_local_start) noexcept {
    // 1970-01-01 was Thursday (wday 4), so Sunday 00:00 of week 0 is -4 days.
    constexpr std::int64_t kWeekEpochOffset = -4 * kSecondsPerDay;
    try {
        SmallIntervalBuf<128> unit_intervals;
        SmallIntervalBuf<512> concrete;
        bool has_first_declared = false;
        std::int64_t first_declared_start = 0;

        if (group_has_weekly) {
            const std::int64_t local_week = floor_div(local_sec - kWeekEpochOffset, kSecondsPerWeek);
            for (const auto& w : windows) {
                if (w.chain_group != group) continue;
                if (w.is_weekly()) {
                    const std::int64_t w_start =
                        static_cast<std::int64_t>(w.start_weekday) * kSecondsPerDay + w.start_second;
                    const std::int64_t w_end_raw =
                        (static_cast<std::int64_t>(w.end_weekday) * kSecondsPerDay + w.end_second) %
                        kSecondsPerWeek;
                    const std::int64_t dur = (w_end_raw - w_start + kSecondsPerWeek) % kSecondsPerWeek;
                    if (dur <= 0) continue;
                    if (!has_first_declared) {
                        first_declared_start = w_start;
                        has_first_declared = true;
                    }
                    if (w_start + dur <= kSecondsPerWeek) {
                        unit_intervals.push_back({w_start, w_start + dur});
                    } else {
                        unit_intervals.push_back({w_start, kSecondsPerWeek});
                        unit_intervals.push_back({0, (w_start + dur) - kSecondsPerWeek});
                    }
                    for (std::int64_t wk = local_week - 2; wk <= local_week + 1; ++wk) {
                        const std::int64_t base = kWeekEpochOffset + wk * kSecondsPerWeek + w_start;
                        concrete.push_back({base, base + dur});
                    }
                } else {
                    const std::int64_t dur = w.start_second < w.end_second
                        ? static_cast<std::int64_t>(w.end_second - w.start_second)
                        : static_cast<std::int64_t>(kSecondsPerDay - w.start_second + w.end_second);
                    if (dur <= 0) continue;
                    for (int wd = 0; wd < 7; ++wd) {
                        if ((w.weekdays & static_cast<std::uint8_t>(1U << wd)) == 0) continue;
                        const std::int64_t w_start =
                            static_cast<std::int64_t>(wd) * kSecondsPerDay + w.start_second;
                        if (!has_first_declared) {
                            first_declared_start = w_start;
                            has_first_declared = true;
                        }
                        if (w_start + dur <= kSecondsPerWeek) {
                            unit_intervals.push_back({w_start, w_start + dur});
                        } else {
                            unit_intervals.push_back({w_start, kSecondsPerWeek});
                            unit_intervals.push_back({0, (w_start + dur) - kSecondsPerWeek});
                        }
                        for (std::int64_t wk = local_week - 2; wk <= local_week + 1; ++wk) {
                            const std::int64_t base = kWeekEpochOffset + wk * kSecondsPerWeek + w_start;
                            concrete.push_back({base, base + dur});
                        }
                    }
                }
            }
            merge_local_intervals(concrete);
            const LocalInterval* matched = nullptr;
            for (std::size_t i = 0; i < concrete.size(); ++i) {
                if (local_sec >= concrete[i].start && local_sec < concrete[i].end) {
                    matched = &concrete[i];
                    break;
                }
            }
            if (matched == nullptr) return fallback_local_start;
            if (matched->end - matched->start >= 2 * kSecondsPerWeek) {
                return kWeekEpochOffset + local_week * kSecondsPerWeek;
            }
            const std::int64_t cycle_origin =
                find_declared_cycle_origin(unit_intervals, kSecondsPerWeek, first_declared_start);
            const std::int64_t target_cycle =
                floor_div(matched->start - kWeekEpochOffset - cycle_origin, kSecondsPerWeek);
            std::int64_t anchor = matched->start;
            for (std::size_t i = 0; i < concrete.size(); ++i) {
                const std::int64_t iv_cycle =
                    floor_div(concrete[i].start - kWeekEpochOffset - cycle_origin, kSecondsPerWeek);
                if (iv_cycle == target_cycle && concrete[i].start < anchor) {
                    anchor = concrete[i].start;
                }
            }
            return anchor;
        }

        const std::int64_t local_day = floor_div(local_sec, kSecondsPerDay);
        for (const auto& w : windows) {
            if (w.chain_group != group || w.is_weekly()) continue;
            const std::int64_t dur = w.start_second < w.end_second
                ? static_cast<std::int64_t>(w.end_second - w.start_second)
                : static_cast<std::int64_t>(kSecondsPerDay - w.start_second + w.end_second);
            if (dur <= 0) continue;
            if (!has_first_declared) {
                first_declared_start = static_cast<std::int64_t>(w.start_second);
                has_first_declared = true;
            }
            if (w.start_second < w.end_second) {
                unit_intervals.push_back({w.start_second, w.end_second});
            } else {
                unit_intervals.push_back({w.start_second, kSecondsPerDay});
                unit_intervals.push_back({0, w.end_second});
            }
            for (std::int64_t day = local_day - 3; day <= local_day + 2; ++day) {
                const int wday = weekday_from_days(day);
                if ((w.weekdays & static_cast<std::uint8_t>(1U << wday)) == 0) continue;
                const std::int64_t s = day * kSecondsPerDay + w.start_second;
                concrete.push_back({s, s + dur});
            }
        }
        merge_local_intervals(concrete);
        const LocalInterval* matched = nullptr;
        for (std::size_t i = 0; i < concrete.size(); ++i) {
            if (local_sec >= concrete[i].start && local_sec < concrete[i].end) {
                matched = &concrete[i];
                break;
            }
        }
        if (matched == nullptr) return fallback_local_start;
        if (matched->end - matched->start >= 4 * kSecondsPerDay) {
            return local_day * kSecondsPerDay;
        }
        const std::int64_t cycle_origin =
            find_declared_cycle_origin(unit_intervals, kSecondsPerDay, first_declared_start);
        const std::int64_t target_day = floor_div(matched->start - cycle_origin, kSecondsPerDay);
        std::int64_t anchor = matched->start;
        for (std::size_t i = 0; i < concrete.size(); ++i) {
            if (floor_div(concrete[i].start - cycle_origin, kSecondsPerDay) == target_day &&
                concrete[i].start < anchor) {
                anchor = concrete[i].start;
            }
        }
        return anchor;
    } catch (...) {
        return fallback_local_start;
    }
}

bool plain(std::string_view value) noexcept {
    for (const unsigned char ch : value)
        if (ch < 0x20 || ch == 0x7f)
            return false;
    return true;
}
bool secret_equal(std::string_view first, std::string_view second) noexcept {
    // Fixed-length constant-time comparison preventing compiler short-circuiting
    // and avoiding length-oracle timing differences across credential inputs.
    volatile std::size_t difference = first.size() ^ second.size();
    const std::size_t size = std::max(first.size(), second.size());
    for (std::size_t i = 0; i < size; ++i) {
        const unsigned char a = i < first.size() ? static_cast<unsigned char>(first[i]) : 0U;
        const unsigned char b = i < second.size() ? static_cast<unsigned char>(second[i]) : 0U;
        difference = difference | static_cast<std::size_t>(a ^ b);
    }
    return difference == 0;
}
bool managed(std::uint32_t field_tag) noexcept {
    if (detail::is_managed_tag(field_tag)) return true;
    for (const auto value : {
             tag::encrypt_method,
             tag::heart_bt_int,
             tag::reset_seq_num_flag,
             tag::username,
             tag::password,
             tag::default_appl_ver_id,
         })
        if (field_tag == value)
            return true;
    return false;
}
} // namespace

Status SessionSchedule::validate() const noexcept {
    if (!enabled)
        return Status::success();
    if (!timezone.empty() && !load_iana_zone(timezone))
        return {ErrorCode::invalid_config};
    if (!windows.empty()) {
        if (windows.size() > 64) return {ErrorCode::invalid_config};
        for (const auto& win : windows) {
            if (!win.validate().ok()) return {ErrorCode::invalid_config};
        }
        return Status::success();
    }
    if (weekdays == 0 || (weekdays & ~all_weekdays_mask) != 0 ||
        start_second_utc >= seconds_per_day || end_second_utc > seconds_per_day ||
        start_second_utc == end_second_utc)
        return {ErrorCode::invalid_config};
    return Status::success();
}

std::int64_t SessionSchedule::window_id(std::chrono::system_clock::time_point time) const noexcept {
    using namespace std::chrono;
    if (!enabled || !validate().ok())
        return 0;
    const auto zone = load_iana_zone(timezone);
    if (!zone) return 0;

    const std::int64_t utc_sec = duration_cast<seconds>(time.time_since_epoch()).count();
    const std::int64_t local_sec = utc_sec + zone->offset_at(utc_sec);

    std::int64_t matched_local_start = 0;
    std::uint16_t matched_group = 0;
    bool matched_weekly = false;
    bool matched = false;

    if (windows.empty()) {
        const auto single = ScheduleWindow::daily(weekdays, start_second_utc, end_second_utc, 0);
        matched = match_window_local(single, local_sec, matched_local_start);
    } else {
        for (const auto& win : windows) {
            std::int64_t candidate_start = 0;
            if (match_window_local(win, local_sec, candidate_start)) {
                matched = true;
                matched_local_start = candidate_start;
                matched_group = win.chain_group;
                matched_weekly = win.is_weekly();
                break;
            }
        }
    }
    if (!matched) return 0;

    // Canonicalize chained segments sharing the same non-zero chain_group to a single logical window_id,
    // merging contiguous cross-midnight / cross-week segments and anchoring by the true periodic cycle start.
    if (matched_group != 0 && !windows.empty()) {
        bool group_has_weekly = matched_weekly;
        for (const auto& w : windows) {
            if (w.chain_group == matched_group && w.is_weekly()) {
                group_has_weekly = true;
                break;
            }
        }
        matched_local_start = canonicalize_chained_local_start(
            windows, matched_group, group_has_weekly, local_sec, matched_local_start);
    }

    const std::int64_t start_utc = zone->local_to_utc(matched_local_start);
    return start_utc == 0 ? 1 : start_utc;
}

Status validate_session_settings(const SessionSettings &settings, bool acceptor, bool tls_enabled) noexcept {
    if (begin_string(settings.version).empty() ||
        (settings.version == FixVersion::fixt11 && !valid_appl_ver_id(settings.default_appl_ver_id)))
        return {ErrorCode::unsupported_protocol};
    if (!settings.schedule.validate().ok() || !plain(settings.qualifier) ||
        settings.qualifier.size() > max_qualifier_bytes ||
        !plain(settings.logon.username) || !plain(settings.logon.password) ||
        settings.logon.username.size() > max_credential_user_bytes ||
        settings.logon.password.size() > max_credential_secret_bytes ||
        settings.logon.extra_fields.size() > max_logon_extra_fields ||
        (settings.logon.request_sequence_reset && !settings.allow_sequence_reset) ||
        (settings.schedule.reset_on_schedule_boundary &&
         (!settings.schedule.enabled || !settings.allow_sequence_reset)))
        return {ErrorCode::invalid_config};
    if (settings.unexpected_field_policy != UnexpectedFieldPolicy::reject &&
        settings.unexpected_field_policy != UnexpectedFieldPolicy::ignore_with_metric &&
        settings.unexpected_field_policy != UnexpectedFieldPolicy::passthrough)
        return {ErrorCode::invalid_config};
    if (settings.schema != nullptr) {
        if (settings.schema->messages.empty())
            return {ErrorCode::schema_mismatch};
        if (!settings.schema->matches_session(settings.version, settings.default_appl_ver_id))
            return {ErrorCode::unsupported_protocol, tag::begin_string};
    }
    const auto session_hints = settings.schema_wire_hints.length_data_pairs;
    for (std::size_t i = 0; i < session_hints.size(); ++i) {
        const auto left = session_hints[i];
        if (left.length_tag == 0 || left.data_tag == 0 || left.length_tag == left.data_tag)
            return {ErrorCode::invalid_config};
        for (std::size_t j = i + 1; j < session_hints.size(); ++j) {
            const auto right = session_hints[j];
            const bool conflict =
                (left.length_tag == right.length_tag && left.data_tag != right.data_tag) ||
                (left.data_tag == right.data_tag && left.length_tag != right.length_tag) ||
                (left.length_tag == right.data_tag && left.data_tag != right.length_tag) ||
                (left.data_tag == right.length_tag && left.length_tag != right.data_tag);
            if (conflict) return {ErrorCode::invalid_config};
        }
    }
    for (std::size_t i = 0; i < settings.logon.extra_fields.size(); ++i) {
        const auto &field = settings.logon.extra_fields[i];
        if (field.tag == 0 || field.tag > max_fix_tag || managed(field.tag) || field.value.empty() ||
            field.value.size() > max_credential_secret_bytes || !plain(field.value))
            return {ErrorCode::invalid_config, static_cast<int>(field.tag)};
        for (std::size_t j = 0; j < i; ++j)
            if (settings.logon.extra_fields[j].tag == field.tag)
                return {ErrorCode::duplicate_field, static_cast<int>(field.tag)};
    }
    const auto &auth = settings.authentication;
    if (auth.method != AuthenticationMethod::none && auth.method != AuthenticationMethod::credentials &&
        auth.method != AuthenticationMethod::callback)
        return {ErrorCode::invalid_config};
    if (!plain(auth.username) || !plain(auth.password) ||
        auth.username.size() > max_credential_user_bytes ||
        auth.password.size() > max_credential_secret_bytes)
        return {ErrorCode::invalid_config};
    if (auth.method != AuthenticationMethod::none && !acceptor)
        return {ErrorCode::invalid_config};
    if (auth.method == AuthenticationMethod::credentials && (auth.username.empty() || auth.password.empty()))
        return {ErrorCode::invalid_config};
    if (auth.method == AuthenticationMethod::callback && !auth.verify)
        return {ErrorCode::invalid_config};
    if (auth.method != AuthenticationMethod::none && auth.require_tls && !tls_enabled)
        return {ErrorCode::invalid_config};
    if (settings.flow_control) {
        const auto &flow = *settings.flow_control;
        if (flow.max_pending_messages <= 8 || flow.max_pending_bytes == 0 ||
            flow.max_pending_inbound_messages == 0 || flow.max_pending_inbound_bytes == 0 ||
            flow.max_delivery_age_ms == 0 || flow.receive_pause_timeout_ms == 0 || flow.write_stall_ms == 0)
            return {ErrorCode::invalid_config};
    }
    return Status::success();
}

Status authenticate_logon(const AuthenticationConfig &auth, const FlatMessageView &message,
                          bool tls_enabled) noexcept {
    if (auth.method == AuthenticationMethod::none)
        return Status::success();
    if (auth.require_tls && !tls_enabled)
        return {ErrorCode::authentication_failed};
    if (auth.method == AuthenticationMethod::callback) {
        try {
            return auth.verify ? auth.verify(message) : Status{ErrorCode::authentication_failed};
        } catch (...) {
            return {ErrorCode::authentication_failed};
        }
    }
    const auto username = message.find_unique(tag::username);
    const auto password = message.find_unique(tag::password);
    if (!username.ok() || !password.ok() ||
        username.value().value.size() > max_credential_user_bytes ||
        password.value().value.size() > max_credential_secret_bytes)
        return {ErrorCode::authentication_failed};
    const bool valid_user = secret_equal(username.value().value, auth.username);
    const bool valid_password = secret_equal(password.value().value, auth.password);
    return valid_user && valid_password ? Status::success() : Status{ErrorCode::authentication_failed};
}

} // namespace nimblefix
