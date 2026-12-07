#pragma once

#include <optional>
#include <string>
#include <string_view>

struct sqlite3;

namespace starling::persistence {

// Parses ISO-8601 UTC / offset / legacy timezone-less timestamps (and YYYY-MM-DD
// dates) into an exact, fixed-width 30-character UTC key:
//   YYYY-MM-DDTHH:MM:SS.NNNNNNNNNZ
// Exact lexicographical order matches exact mathematical instant order to 1 ns.
// Returns std::nullopt on invalid calendar dates, out-of-range fields,
// embedded NUL bytes, or unsupported formats.
[[nodiscard]] std::optional<std::string> canonical_utc_timestamp_key(std::string_view raw);

// Normalizes an ISO-8601 timestamp to canonical minimal UTC `YYYY-MM-DDTHH:MM:SS(.frac)?Z`
// with trailing fractional zeros stripped, preserving up to 9 fractional digits.
// When require_tz is true, an explicit 'Z' or '±HH:MM' offset is required and
// date-only strings are rejected.
[[nodiscard]] std::optional<std::string> normalize_utc_timestamp(std::string_view raw,
                                                                 bool require_tz = false);

// Exact nanosecond instant comparison (<0, 0, >0), or std::nullopt if either
// timestamp is empty or unparseable.
[[nodiscard]] std::optional<int> try_compare_timestamps(std::string_view lhs,
                                                        std::string_view rhs);

// Registers Starling deterministic SQLite scalar functions (starling_ts_key)
// on an open sqlite3 handle. Safe to call repeatedly.
void register_sqlite_functions(sqlite3* db);

}  // namespace starling::persistence
