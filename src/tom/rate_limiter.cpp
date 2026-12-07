#include "starling/tom/rate_limiter.hpp"

#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"

#include <sqlite3.h>
#include <stdexcept>
#include <string>

namespace starling::tom::rate_limiter {

bool allow_tom_inferred_write(
        persistence::Connection& conn,
        std::string_view tenant_id,
        std::string_view holder_id,
        std::string_view subject_id,
        std::string_view predicate,
        std::string_view canonical_object_hash,
        std::string_view as_of_iso8601) {

    const auto norm_as_of = persistence::normalize_utc_timestamp(as_of_iso8601, /*require_tz=*/false);
    if (!norm_as_of.has_value()) {
        throw std::runtime_error(
            std::string("rate_limiter: cannot parse timestamp: ") + std::string(as_of_iso8601));
    }
    const auto window_start = persistence::shift_utc_timestamp(
        as_of_iso8601, -600, /*require_tz=*/false);
    if (!window_start.has_value()) {
        throw std::runtime_error(
            std::string("rate_limiter: cannot shift window start: ") + std::string(as_of_iso8601));
    }

    const std::string& window_start_str = *window_start;
    const std::string& as_of_str = *norm_as_of;

    sqlite3* db = conn.raw();
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db,
        "SELECT 1 FROM statements"
        " WHERE tenant_id            = ?"
        "   AND holder_id            = ?"
        "   AND subject_id           = ?"
        "   AND predicate            = ?"
        "   AND canonical_object_hash = ?"
        "   AND provenance           = 'tom_inferred'"
        "   AND starling_ts_key(observed_at) >= starling_ts_key(?)"
        "   AND starling_ts_key(observed_at) <= starling_ts_key(?)"
        " LIMIT 1",
        -1, &raw, nullptr) != SQLITE_OK) {
        throw std::runtime_error(
            std::string("rate_limiter: prepare failed: ") + sqlite3_errmsg(db));
    }
    persistence::StmtHandle h(raw);

    persistence::detail::bind_sv(h.get(), 1, tenant_id);
    persistence::detail::bind_sv(h.get(), 2, holder_id);
    persistence::detail::bind_sv(h.get(), 3, subject_id);
    persistence::detail::bind_sv(h.get(), 4, predicate);
    persistence::detail::bind_sv(h.get(), 5, canonical_object_hash);
    persistence::detail::bind_sv(h.get(), 6, window_start_str);
    persistence::detail::bind_sv(h.get(), 7, as_of_str);

    const int rc = sqlite3_step(h.get());
    if (rc == SQLITE_DONE) {
        return true;   // No matching row — write is allowed.
    }
    if (rc == SQLITE_ROW) {
        return false;  // Duplicate within window — reject.
    }
    throw std::runtime_error(
        std::string("rate_limiter: step failed: ") + sqlite3_errmsg(db));
}

}  // namespace starling::tom::rate_limiter
