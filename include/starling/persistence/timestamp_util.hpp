#pragma once

#include <cstdint>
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

// Normalizes an ISO-8601 timestamp to UTC and shifts it by delta_seconds
// while preserving full 9-digit subsecond precision (trimmed canonically).
[[nodiscard]] std::optional<std::string> shift_utc_timestamp(std::string_view raw,
                                                             std::int64_t delta_seconds,
                                                             bool require_tz = false);

// Resolves effective as_of cutoff for (tenant_id, holder_id): when
// use_holder_cutoff is true and holder_read_cutoffs has a row for the holder,
// returns max(defaulted_as_of, cutoff_ts) under exact starling_ts_key order.
[[nodiscard]] std::string apply_holder_read_cutoff(sqlite3* raw_db,
                                                   std::string_view tenant_id,
                                                   std::string_view holder_id,
                                                   std::string_view as_of_iso8601,
                                                   bool use_holder_cutoff);

// Registers Starling deterministic SQLite scalar functions (starling_ts_key)
// on an open sqlite3 handle. Safe to call repeatedly.
void register_sqlite_functions(sqlite3* raw_db);

}  // namespace starling::persistence
