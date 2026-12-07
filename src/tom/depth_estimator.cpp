#include "starling/tom/depth_estimator.hpp"

#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"

#include <sqlite3.h>
#include <map>
#include <stdexcept>
#include <string>

namespace starling::tom::depth_estimator {

namespace {

// Minimum statements at a given nesting_depth d (for d >= 2) before we credit
// the partner with the corresponding order d+1. Mirrors the legacy top tier:
// historically count>=3 at depth=1 mapped to order 2, so 3 is the bar for
// crediting any deeper demonstrated order.
constexpr int kMinCountForDepth = 3;

// Map the partner's raw nesting_depth=1 statement count to the legacy ToM
// order {0,1,2}. Retained verbatim as the floor for the depth-0/1 tier so
// shallow partners keep their historical outputs byte-for-byte.
int count_to_depth(int count) {
    if (count >= 3) return 2;
    if (count >= 1) return 1;
    return 0;
}

// Fold a partner's per-depth statement histogram (nesting_depth -> count over
// the 7-day window) into the highest order they have demonstrated. A statement
// at nesting_depth=d demonstrates order d+1. The legacy depth-1 mapping is the
// floor; any depth d>=2 with at least kMinCountForDepth statements lifts the
// result to max(result, d+1). No longer saturates at 2.
int histogram_to_order(const std::map<int, int>& depth_counts) {
    int depth1_count = 0;
    if (auto it = depth_counts.find(1); it != depth_counts.end()) {
        depth1_count = it->second;
    }
    int order = count_to_depth(depth1_count);  // legacy {0,1,2} floor
    for (const auto& [depth, count] : depth_counts) {
        if (depth >= 2 && count >= kMinCountForDepth) {
            const int demonstrated_order = depth + 1;
            if (demonstrated_order > order) order = demonstrated_order;
        }
    }
    return order;
}

}  // namespace

int estimate(
        persistence::Connection& conn,
        std::string_view partner_cognizer_id,
        std::string_view tenant_id,
        std::string_view as_of_iso8601) {

    const auto norm_as_of = persistence::normalize_utc_timestamp(as_of_iso8601, /*require_tz=*/false);
    if (!norm_as_of.has_value()) {
        throw std::runtime_error(
            std::string("depth_estimator: cannot parse timestamp: ") + std::string(as_of_iso8601));
    }
    sqlite3* db = conn.raw();

    // --- Cache lookup ---
    // Require BOTH last_recomputed_at <= as_of AND last_recomputed_at + 1h > as_of so
    // a future cached estimate never leaks backwards into an earlier historical query.
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT nesting_depth_1_count_7d, last_recomputed_at"
            " FROM tom_depth_estimator_cache"
            " WHERE tenant_id = ? AND partner_id = ?",
            -1, &raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error(
                std::string("depth_estimator: prepare cache select failed: ")
                + sqlite3_errmsg(db));
        }
        persistence::StmtHandle h(raw);

        persistence::detail::bind_sv(h.get(), 1, tenant_id);
        persistence::detail::bind_sv(h.get(), 2, partner_cognizer_id);

        const int rc = sqlite3_step(h.get());
        if (rc == SQLITE_ROW) {
            const int cached_order = sqlite3_column_int(h.get(), 0);
            const std::string recomputed_str = persistence::detail::column_text_exact(h.get(), 1);
            if (!recomputed_str.empty()) {
                const auto cmp_lo = persistence::try_compare_timestamps(recomputed_str, *norm_as_of);
                const auto expiry = persistence::shift_utc_timestamp(recomputed_str, 3600, /*require_tz=*/false);
                if (cmp_lo.has_value() && *cmp_lo <= 0) {
                    if (!expiry.has_value()) {
                        // Near year 9999 overflow boundary: still valid within 1h forward.
                        return cached_order;
                    }
                    const auto cmp_hi = persistence::try_compare_timestamps(*expiry, *norm_as_of);
                    if (cmp_hi.has_value() && *cmp_hi > 0) {
                        return cached_order;
                    }
                }
            }
        } else if (rc != SQLITE_DONE) {
            throw std::runtime_error(
                std::string("depth_estimator: step cache select failed: ")
                + sqlite3_errmsg(db));
        }
    }

    // --- Cache miss or expired: recompute ---
    const auto window_start = persistence::shift_utc_timestamp(
        as_of_iso8601, -(7LL * 24 * 3600), /*require_tz=*/false);
    const std::string window_start_str = window_start.value_or("0001-01-01T00:00:00Z");
    const std::string& as_of_str = *norm_as_of;

    // Read the partner's qualifying statements grouped by nesting_depth over
    // the 7-day window. Folding the histogram (rather than counting a single
    // depth) lets estimate() reflect the deepest order the partner demonstrated.
    std::map<int, int> depth_counts;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT nesting_depth, COUNT(*) FROM statements"
            " WHERE tenant_id  = ?"
            "   AND holder_id  = ?"
            "   AND starling_ts_key(observed_at) >= starling_ts_key(?)"
            "   AND starling_ts_key(observed_at) <= starling_ts_key(?)"
            "   AND consolidation_state IN ('consolidated', 'archived')"
            " GROUP BY nesting_depth",
            -1, &raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error(
                std::string("depth_estimator: prepare count failed: ")
                + sqlite3_errmsg(db));
        }
        persistence::StmtHandle h(raw);

        persistence::detail::bind_sv(h.get(), 1, tenant_id);
        persistence::detail::bind_sv(h.get(), 2, partner_cognizer_id);
        persistence::detail::bind_sv(h.get(), 3, window_start_str);
        persistence::detail::bind_sv(h.get(), 4, as_of_str);

        int rc = sqlite3_step(h.get());
        while (rc == SQLITE_ROW) {
            const int depth = sqlite3_column_int(h.get(), 0);
            const int rows  = sqlite3_column_int(h.get(), 1);
            depth_counts[depth] = rows;
            rc = sqlite3_step(h.get());
        }
        if (rc != SQLITE_DONE) {
            throw std::runtime_error(
                std::string("depth_estimator: step count failed: ")
                + sqlite3_errmsg(db));
        }
    }

    const int demonstrated_order = histogram_to_order(depth_counts);

    // --- UPSERT cache row ---
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO tom_depth_estimator_cache"
            "  (tenant_id, partner_id, nesting_depth_1_count_7d, last_recomputed_at)"
            " VALUES (?, ?, ?, ?)",
            -1, &raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error(
                std::string("depth_estimator: prepare upsert failed: ")
                + sqlite3_errmsg(db));
        }
        persistence::StmtHandle h(raw);

        persistence::detail::bind_sv(h.get(), 1, tenant_id);
        persistence::detail::bind_sv(h.get(), 2, partner_cognizer_id);
        // Persist the folded order; the cache column now holds the estimate()
        // result directly (read back verbatim on a cache hit).
        sqlite3_bind_int(h.get(), 3, demonstrated_order);
        persistence::detail::bind_sv(h.get(), 4, as_of_str);

        if (sqlite3_step(h.get()) != SQLITE_DONE) {
            throw std::runtime_error(
                std::string("depth_estimator: step upsert failed: ")
                + sqlite3_errmsg(db));
        }
    }

    return demonstrated_order;
}

}  // namespace starling::tom::depth_estimator
