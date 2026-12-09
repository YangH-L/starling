#include "starling/vector/vector_index.hpp"
#include "starling/vector/vector_math.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/connection.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace starling::vector {

using starling::persistence::detail::bind_sv;
using starling::persistence::detail::column_text_exact;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;

std::string search_scope_sql_where(std::string_view alias) {
    const std::string prefix = alias.empty() ? std::string() : (std::string(alias) + ".");
    return
        "   AND (:scope_holder = '' OR " + prefix + "holder_id = :scope_holder)"
        "   AND (:scope_persp = '' OR " + prefix + "holder_perspective = :scope_persp)"
        "   AND (:scope_visible_only = 0 OR ((" + prefix + "consolidation_state IN ('consolidated','archived')"
        "                                     OR (:scope_include_volatile = 1 AND " + prefix + "consolidation_state = 'volatile'))"
        "                                    AND " + prefix + "review_status NOT IN ('rejected','pending_review')))"
        "   AND (:scope_exclude_tom = 0 OR " + prefix + "provenance <> 'tom_inferred')"
        "   AND (:scope_exclude_stmt_obj = 0 OR " + prefix + "object_kind <> 'statement')"
        "   AND (:scope_viewer = '' OR " + prefix + "perceived_by_json IS NULL OR " + prefix + "perceived_by_json = ''"
        "        OR (json_valid(" + prefix + "perceived_by_json) AND json_type(" + prefix + "perceived_by_json) = 'array'"
        "            AND (json_array_length(" + prefix + "perceived_by_json) = 0"
        "                 OR (EXISTS (SELECT 1 FROM json_each(" + prefix + "perceived_by_json) AS _pb"
        "                             WHERE _pb.value = :scope_viewer)"
        "                     AND EXISTS (SELECT 1 FROM json_each(" + prefix + "perceived_by_json) AS _pb_owner"
        "                                 WHERE _pb_owner.value = " + prefix + "holder_id)))))"
        "   AND (:scope_as_of = '' OR ("
        "        starling_ts_key(:scope_as_of) IS NOT NULL"
        "        AND (" + prefix + "observed_at IS NULL OR " + prefix + "observed_at = ''"
        "             OR (starling_ts_key(" + prefix + "observed_at) IS NOT NULL"
        "                 AND starling_ts_key(" + prefix + "observed_at) <= starling_ts_key(:scope_as_of)))"
        "        AND (" + prefix + "valid_from IS NULL OR " + prefix + "valid_from = ''"
        "             OR (starling_ts_key(" + prefix + "valid_from) IS NOT NULL"
        "                 AND starling_ts_key(" + prefix + "valid_from) <= starling_ts_key(:scope_as_of)))"
        "        AND (" + prefix + "valid_to IS NULL OR " + prefix + "valid_to = ''"
        "             OR (starling_ts_key(" + prefix + "valid_to) IS NOT NULL"
        "                 AND starling_ts_key(" + prefix + "valid_to) > starling_ts_key(:scope_as_of)))))";
}

void bind_search_scope_where(sqlite3_stmt* stmt, const SearchScope& scope) {
    auto bind_named_sv = [&](const char* name, std::string_view val) {
        const int idx = sqlite3_bind_parameter_index(stmt, name);
        if (idx > 0) {
            bind_sv(stmt, idx, val);
        }
    };
    auto bind_named_int = [&](const char* name, int val) {
        const int idx = sqlite3_bind_parameter_index(stmt, name);
        if (idx > 0) {
            sqlite3_bind_int(stmt, idx, val);
        }
    };
    const std::string holder = scope.holder_id.value_or("");
    const std::string persp = scope.holder_perspective.value_or("");
    const std::string as_of = scope.as_of_iso8601.value_or("");
    const std::string viewer = scope.viewer_id.value_or(holder);
    bind_named_sv(":scope_holder", holder);
    bind_named_sv(":scope_persp", persp);
    bind_named_int(":scope_visible_only", scope.visible_only ? 1 : 0);
    bind_named_int(":scope_include_volatile", scope.include_volatile ? 1 : 0);
    bind_named_int(":scope_exclude_tom", scope.exclude_tom_inferred ? 1 : 0);
    bind_named_int(":scope_exclude_stmt_obj", scope.exclude_statement_objects ? 1 : 0);
    bind_named_sv(":scope_viewer", viewer);
    bind_named_sv(":scope_as_of", as_of);
}

void SqliteBlobVectorIndex::insert(
    persistence::Connection& conn,
    std::string_view stmt_id,
    std::string_view tenant_id,
    const std::vector<float>& vec)
{
    const char* sql =
        "INSERT INTO statement_vectors"
        "(stmt_id,tenant_id,index_vector,raw_embedding,dim,model,status,embedded_at)"
        " VALUES(?,?,?,?,?,'stub','embedded','1970-01-01T00:00:00Z')"
        " ON CONFLICT(tenant_id,stmt_id) DO UPDATE SET"
        "   index_vector=excluded.index_vector,"
        "   raw_embedding=excluded.raw_embedding,"
        "   dim=excluded.dim,"
        "   model=excluded.model,"
        "   status='embedded',"
        "   embedded_at=excluded.embedded_at";

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(conn.raw(), "SqliteBlobVectorIndex::insert prepare");
    StmtHandle h(raw);

    bind_sv(h.get(), 1, stmt_id);
    bind_sv(h.get(), 2, tenant_id);

    const std::string blob = to_blob(vec);
    sqlite3_bind_blob(h.get(), 3, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
    sqlite3_bind_blob(h.get(), 4, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(h.get(), 5, static_cast<int>(vec.size()));

    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(conn.raw(), "SqliteBlobVectorIndex::insert step");
}

std::vector<ScoredId> SqliteBlobVectorIndex::search_topk(
    persistence::Connection& conn,
    const std::vector<float>& query,
    int k,
    const SearchScope& scope)
{
    if (k <= 0) {
        return {};
    }

    const std::string sql =
        "SELECT v.stmt_id, v.index_vector"
        " FROM statement_vectors v"
        " JOIN statements s ON s.id = v.stmt_id AND s.tenant_id = v.tenant_id"
        " WHERE v.tenant_id = :scope_tenant AND v.status = 'embedded'" +
        search_scope_sql_where("s");

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(conn.raw(), sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(conn.raw(), "SqliteBlobVectorIndex::search_topk prepare");
    }
    StmtHandle h(raw);

    const int tenant_idx = sqlite3_bind_parameter_index(h.get(), ":scope_tenant");
    bind_sv(h.get(), tenant_idx, scope.tenant_id);
    bind_search_scope_where(h.get(), scope);

    std::vector<ScoredId> results;
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        std::string sid = column_text_exact(h.get(), 0);

        const void* blob_ptr = sqlite3_column_blob(h.get(), 1);
        int blob_bytes = sqlite3_column_bytes(h.get(), 1);
        std::string blob_data(static_cast<const char*>(blob_ptr), static_cast<size_t>(blob_bytes));
        std::vector<float> vec = from_blob(blob_data);

        double score = cosine(query, vec);
        results.push_back({std::move(sid), score});
    }

    std::sort(results.begin(), results.end(),
              [](const ScoredId& a, const ScoredId& b) { return a.score > b.score; });

    if (static_cast<int>(results.size()) > k)
        results.resize(static_cast<size_t>(k));

    return results;
}

void SqliteBlobVectorIndex::remove(
    persistence::Connection& conn,
    std::string_view stmt_id,
    std::string_view tenant_id)
{
    const char* sql = "DELETE FROM statement_vectors WHERE stmt_id=? AND tenant_id=?";

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(conn.raw(), "SqliteBlobVectorIndex::remove prepare");
    StmtHandle h(raw);

    bind_sv(h.get(), 1, stmt_id);
    bind_sv(h.get(), 2, tenant_id);

    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(conn.raw(), "SqliteBlobVectorIndex::remove step");
}

}  // namespace starling::vector
