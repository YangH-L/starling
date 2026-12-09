#include "starling/persistence/timestamp_util.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"

#include <sqlite3.h>

#include <chrono>

namespace starling::persistence {
namespace {

bool is_digit(char chr) noexcept {
    return chr >= '0' && chr <= '9';
}

std::optional<int> parse_digits(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    int val = 0;
    for (const char chr : text) {
        if (!is_digit(chr)) {
            return std::nullopt;
        }
        val = (val * 10) + (chr - '0');
    }
    return val;
}

struct ParsedUtcInstant {
    int year = 0;
    unsigned month = 0;
    unsigned day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    std::string frac_nanos;  // exact 9 zero-padded digits
};

std::optional<ParsedUtcInstant> parse_to_utc(std::string_view raw, bool require_tz) {
    if (raw.empty() || raw.size() > 64 || raw.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }

    // Date-only: YYYY-MM-DD (only accepted when require_tz == false for legacy bounds/comparisons)
    if (raw.size() == 10) {
        if (require_tz || raw[4] != '-' || raw[7] != '-') {
            return std::nullopt;
        }
        const auto year = parse_digits(raw.substr(0, 4));
        const auto month = parse_digits(raw.substr(5, 2));
        const auto day = parse_digits(raw.substr(8, 2));
        if (!year || !month || !day || *year < 1 || *year > 9999 || *month < 1 || *day < 1) {
            return std::nullopt;
        }
        const std::chrono::year_month_day ymd{
            std::chrono::year{*year},
            std::chrono::month{static_cast<unsigned>(*month)},
            std::chrono::day{static_cast<unsigned>(*day)}};
        if (!ymd.ok()) {
            return std::nullopt;
        }
        return ParsedUtcInstant{
            .year = *year,
            .month = static_cast<unsigned>(*month),
            .day = static_cast<unsigned>(*day),
            .hour = 0,
            .minute = 0,
            .second = 0,
            .frac_nanos = "000000000",
        };
    }

    // Minimum full datetime: YYYY-MM-DDTHH:MM:SS (19 bytes)
    if (raw.size() < 19 || raw[4] != '-' || raw[7] != '-' ||
        (raw[10] != 'T' && raw[10] != 't' && raw[10] != ' ') ||
        raw[13] != ':' || raw[16] != ':') {
        return std::nullopt;
    }

    const auto year = parse_digits(raw.substr(0, 4));
    const auto month = parse_digits(raw.substr(5, 2));
    const auto day = parse_digits(raw.substr(8, 2));
    const auto hour = parse_digits(raw.substr(11, 2));
    const auto minute = parse_digits(raw.substr(14, 2));
    const auto second = parse_digits(raw.substr(17, 2));
    if (!year || !month || !day || !hour || !minute || !second) {
        return std::nullopt;
    }
    if (*year < 1 || *year > 9999 || *hour >= 24 || *minute >= 60 || *second >= 60) {
        return std::nullopt;
    }
    const std::chrono::year_month_day ymd{
        std::chrono::year{*year},
        std::chrono::month{static_cast<unsigned>(*month)},
        std::chrono::day{static_cast<unsigned>(*day)}};
    if (!ymd.ok()) {
        return std::nullopt;
    }

    std::size_t pos = 19;
    std::string frac;
    if (pos < raw.size() && raw[pos] == '.') {
        ++pos;
        const std::size_t frac_start = pos;
        while (pos < raw.size() && is_digit(raw[pos])) {
            ++pos;
        }
        const std::size_t frac_len = pos - frac_start;
        if (frac_len == 0 || frac_len > 9) {
            return std::nullopt;
        }
        frac.assign(raw.substr(frac_start, frac_len));
    }
    frac.append(9 - frac.size(), '0');

    int offset_seconds = 0;
    if (pos == raw.size()) {
        if (require_tz) {
            return std::nullopt;
        }
    } else if (pos + 1 == raw.size() && (raw[pos] == 'Z' || raw[pos] == 'z')) {
        offset_seconds = 0;
    } else if (pos + 6 == raw.size() && (raw[pos] == '+' || raw[pos] == '-') &&
               raw[pos + 3] == ':') {
        const auto off_h = parse_digits(raw.substr(pos + 1, 2));
        const auto off_m = parse_digits(raw.substr(pos + 4, 2));
        if (!off_h || !off_m || *off_h >= 24 || *off_m >= 60) {
            return std::nullopt;
        }
        const int sign = (raw[pos] == '+') ? 1 : -1;
        offset_seconds = sign * ((*off_h * 3600) + (*off_m * 60));
    } else {
        return std::nullopt;
    }

    const auto utc_tp = std::chrono::sys_days{ymd}
                      + std::chrono::hours{*hour}
                      + std::chrono::minutes{*minute}
                      + std::chrono::seconds{*second}
                      - std::chrono::seconds{offset_seconds};
    const auto day_point = std::chrono::floor<std::chrono::days>(utc_tp);
    const std::chrono::year_month_day utc_ymd{day_point};
    const int utc_year = static_cast<int>(utc_ymd.year());
    if (utc_year < 1 || utc_year > 9999) {
        return std::nullopt;
    }
    const std::chrono::hh_mm_ss<std::chrono::seconds> tod{utc_tp - day_point};
    return ParsedUtcInstant{
        .year = utc_year,
        .month = static_cast<unsigned>(utc_ymd.month()),
        .day = static_cast<unsigned>(utc_ymd.day()),
        .hour = static_cast<int>(tod.hours().count()),
        .minute = static_cast<int>(tod.minutes().count()),
        .second = static_cast<int>(tod.seconds().count()),
        .frac_nanos = std::move(frac),
    };
}

void append_padded_digits(std::string& out, unsigned int value, std::size_t width) {
    const std::string digits = std::to_string(value);
    if (digits.size() < width) {
        out.append(width - digits.size(), '0');
    }
    out += digits;
}

std::string format_utc_datetime_prefix(const ParsedUtcInstant& parsed) {
    std::string out;
    out.reserve(30);
    append_padded_digits(out, static_cast<unsigned int>(parsed.year), 4);
    out.push_back('-');
    append_padded_digits(out, parsed.month, 2);
    out.push_back('-');
    append_padded_digits(out, parsed.day, 2);
    out.push_back('T');
    append_padded_digits(out, static_cast<unsigned int>(parsed.hour), 2);
    out.push_back(':');
    append_padded_digits(out, static_cast<unsigned int>(parsed.minute), 2);
    out.push_back(':');
    append_padded_digits(out, static_cast<unsigned int>(parsed.second), 2);
    return out;
}

std::optional<std::string> format_minimal_utc(const ParsedUtcInstant& parsed) {
    std::string frac = parsed.frac_nanos;
    while (!frac.empty() && frac.back() == '0') {
        frac.pop_back();
    }
    std::string out = format_utc_datetime_prefix(parsed);
    if (!frac.empty()) {
        out.push_back('.');
        out += frac;
    }
    out.push_back('Z');
    return out;
}

void sqlite_ts_key_fn(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 1 || argv == nullptr) {
        sqlite3_result_null(ctx);
        return;
    }
    sqlite3_value* const arg0 = *argv;
    if (arg0 == nullptr || sqlite3_value_type(arg0) == SQLITE_NULL) {
        sqlite3_result_null(ctx);
        return;
    }
    const unsigned char* raw_text = sqlite3_value_text(arg0);
    const int byte_len = sqlite3_value_bytes(arg0);
    if (raw_text == nullptr || byte_len <= 0) {
        sqlite3_result_null(ctx);
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const std::string_view text_view(reinterpret_cast<const char*>(raw_text),
                                     static_cast<std::size_t>(byte_len));
    if (text_view.find('\0') != std::string_view::npos) {
        sqlite3_result_null(ctx);
        return;
    }
    const auto key = canonical_utc_timestamp_key(text_view);
    if (!key.has_value()) {
        sqlite3_result_null(ctx);
        return;
    }
    sqlite3_result_text(ctx, key->data(), static_cast<int>(key->size()), SQLITE_TRANSIENT);
}

}  // namespace

std::optional<std::string> canonical_utc_timestamp_key(std::string_view raw) {
    const auto parsed = parse_to_utc(raw, /*require_tz=*/false);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    std::string out = format_utc_datetime_prefix(*parsed);
    out.push_back('.');
    out += parsed->frac_nanos;
    out.push_back('Z');
    return out;
}

std::optional<std::string> normalize_utc_timestamp(std::string_view raw, bool require_tz) {
    const auto parsed = parse_to_utc(raw, require_tz);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    return format_minimal_utc(*parsed);
}

std::optional<std::string> shift_utc_timestamp(std::string_view raw,
                                               std::int64_t delta_seconds,
                                               bool require_tz) {
    const auto parsed = parse_to_utc(raw, require_tz);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    const std::chrono::year_month_day ymd{
        std::chrono::year{parsed->year},
        std::chrono::month{parsed->month},
        std::chrono::day{parsed->day}};
    const auto shifted = std::chrono::sys_days{ymd}
                       + std::chrono::hours{parsed->hour}
                       + std::chrono::minutes{parsed->minute}
                       + std::chrono::seconds{parsed->second}
                       + std::chrono::seconds{delta_seconds};
    const auto day_point = std::chrono::floor<std::chrono::days>(shifted);
    const std::chrono::year_month_day shifted_ymd{day_point};
    const int shifted_year = static_cast<int>(shifted_ymd.year());
    if (shifted_year < 1 || shifted_year > 9999) {
        return std::nullopt;
    }
    const std::chrono::hh_mm_ss<std::chrono::seconds> tod{shifted - day_point};
    return format_minimal_utc(ParsedUtcInstant{
        .year = shifted_year,
        .month = static_cast<unsigned>(shifted_ymd.month()),
        .day = static_cast<unsigned>(shifted_ymd.day()),
        .hour = static_cast<int>(tod.hours().count()),
        .minute = static_cast<int>(tod.minutes().count()),
        .second = static_cast<int>(tod.seconds().count()),
        .frac_nanos = parsed->frac_nanos,
    });
}

std::string apply_holder_read_cutoff(sqlite3* raw_db,
                                     std::string_view tenant_id,
                                     std::string_view holder_id,
                                     std::string_view as_of_iso8601,
                                     bool use_holder_cutoff) {
    if (!use_holder_cutoff || raw_db == nullptr || tenant_id.empty() || holder_id.empty() ||
        detail::has_embedded_nul(tenant_id) || detail::has_embedded_nul(holder_id) ||
        detail::has_embedded_nul(as_of_iso8601) ||
        !detail::table_exists(raw_db, "holder_read_cutoffs")) {
        return std::string(as_of_iso8601);
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db,
            "SELECT cutoff_ts FROM holder_read_cutoffs WHERE tenant_id = ?1 AND holder_id = ?2 LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return std::string(as_of_iso8601);
    }
    StmtHandle stmt(raw);
    detail::bind_sv(stmt.get(), 1, tenant_id);
    detail::bind_sv(stmt.get(), 2, holder_id);
    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::string(as_of_iso8601);
    }
    const std::string cutoff_ts = detail::column_text_exact(stmt.get(), 0);
    if (cutoff_ts.empty()) {
        return std::string(as_of_iso8601);
    }
    std::string base = as_of_iso8601.empty()
        ? detail::iso8601_utc(std::chrono::system_clock::now())
        : std::string(as_of_iso8601);
    const auto cmp = try_compare_timestamps(cutoff_ts, base);
    if (cmp.has_value() && *cmp > 0) {
        return normalize_utc_timestamp(cutoff_ts, /*require_tz=*/false).value_or(cutoff_ts);
    }
    return base;
}

std::optional<int> try_compare_timestamps(std::string_view lhs, std::string_view rhs) {
    const auto lhs_key = canonical_utc_timestamp_key(lhs);
    const auto rhs_key = canonical_utc_timestamp_key(rhs);
    if (!lhs_key.has_value() || !rhs_key.has_value()) {
        return std::nullopt;
    }
    if (*lhs_key < *rhs_key) {
        return -1;
    }
    if (*lhs_key > *rhs_key) {
        return 1;
    }
    return 0;
}

void register_sqlite_functions(sqlite3* raw_db) {
    if (raw_db == nullptr) {
        return;
    }
    unsigned int flags = static_cast<unsigned int>(SQLITE_UTF8) |
                         static_cast<unsigned int>(SQLITE_DETERMINISTIC);
#ifdef SQLITE_INNOCUOUS
    flags |= static_cast<unsigned int>(SQLITE_INNOCUOUS);
#endif
    (void)sqlite3_create_function_v2(
        raw_db, "starling_ts_key", 1, static_cast<int>(flags), nullptr,
        sqlite_ts_key_fn, nullptr, nullptr, nullptr);
}

}  // namespace starling::persistence
