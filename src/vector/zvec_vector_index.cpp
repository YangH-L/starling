#include "starling/vector/zvec_vector_index.hpp"

#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/vector/vector_math.hpp"
#include "starling/vector/zvec_primary_key.hpp"

#include <zvec/db/collection.h>
#include <zvec/db/doc.h>
#include <zvec/db/index_params.h>
#include <zvec/db/query.h>
#include <zvec/db/schema.h>

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace starling::vector {

using persistence::StmtHandle;
using persistence::detail::bind_sv;
using persistence::detail::column_text_exact;
using persistence::detail::make_sqlite_error;

namespace {

constexpr const char* kVecField = "dense";
// KNN over-fetch 倍数:zvec 多取候选,SQL scope 精过滤后取 k(候选被 holder/state
// 精过滤掉时仍尽量凑足 k)。
constexpr int kOverFetch = 4;

zvec::CollectionSchema make_schema(int dim) {
    zvec::CollectionSchema schema("starling_vectors");
    // tenant_id:粗过滤属性(zvec filter,InvertIndex 加速)。
    schema.add_field(std::make_shared<zvec::FieldSchema>(
        "tenant_id", zvec::DataType::STRING, /*nullable=*/false,
        std::make_shared<zvec::InvertIndexParams>(false)));
    // dense:向量字段,HNSW + COSINE(对齐 SqliteBlobVectorIndex 的 cosine)。
    schema.add_field(std::make_shared<zvec::FieldSchema>(
        kVecField, zvec::DataType::VECTOR_FP32, static_cast<std::uint32_t>(dim),
        /*nullable=*/false,
        std::make_shared<zvec::HnswIndexParams>(zvec::MetricType::COSINE)));
    return schema;
}

}  // namespace

ZvecVectorIndex::ZvecVectorIndex(const std::string& store_path, int dimension)
    : dim_(dimension) {
    auto schema = make_schema(dimension);
    auto created =
        zvec::Collection::CreateAndOpen(store_path, schema, zvec::CollectionOptions{});
    if (created.has_value()) {
        coll_ = std::move(created).value();
        return;
    }
    // 已存在 → Open(重启复用)。
    auto opened = zvec::Collection::Open(store_path, zvec::CollectionOptions{});
    if (!opened.has_value())
        throw std::runtime_error("ZvecVectorIndex: open '" + store_path +
                                 "' failed: " + opened.error().message());
    coll_ = std::move(opened).value();
}

ZvecVectorIndex::~ZvecVectorIndex() = default;

void ZvecVectorIndex::insert(persistence::Connection& conn,
                             std::string_view stmt_id, std::string_view tenant_id,
                             const std::vector<float>& vec) {
    if (static_cast<int>(vec.size()) != dim_)
        throw std::runtime_error("ZvecVectorIndex::insert: vector dim mismatch (got " +
                                 std::to_string(vec.size()) + ", expect " +
                                 std::to_string(dim_) + ")");
    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    std::optional<persistence::TransactionGuard> tx_guard;
    if (has_zvec_table) {
        tx_guard.emplace(conn);
        const char* sql =
            "INSERT INTO zvec_vectors(tenant_id, stmt_id, vector_blob, deleted) "
            "VALUES(?1, ?2, ?3, 0) "
            "ON CONFLICT(tenant_id, stmt_id) DO UPDATE SET "
            "vector_blob=excluded.vector_blob, deleted=0";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::insert zvec_vectors prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, stmt_id);
        const std::string blob = to_blob(vec);
        sqlite3_bind_blob(h.get(), 3, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::insert zvec_vectors step");
    }

    zvec::Doc doc;
    doc.set_pk(detail::encode_zvec_primary_key(tenant_id, stmt_id));
    doc.set<std::string>("tenant_id", std::string(tenant_id));
    doc.set<std::vector<float>>(kVecField, vec);
    std::vector<zvec::Doc> docs{std::move(doc)};
    auto r = coll_->Upsert(docs);
    if (!r.has_value())
        throw std::runtime_error("ZvecVectorIndex::insert: " + r.error().message());

    // Pre-v1 stores used bare stmt_id as the global PK. Remove that alias after
    // the tenant-scoped upsert so rolling re-embedding cannot return duplicates.
    // A full rebuild is still required to recover historical cross-tenant
    // collisions because the old key could only retain one tenant's vector.
    std::vector<std::string> legacy_pks{std::string(stmt_id)};
    auto cleanup = coll_->Delete(legacy_pks);
    if (!cleanup.has_value())
        throw std::runtime_error("ZvecVectorIndex::insert legacy-key cleanup: " +
                                 cleanup.error().message());

    if (tx_guard.has_value()) {
        tx_guard->commit();
    }
}

std::vector<ScoredId> ZvecVectorIndex::search_topk(persistence::Connection& conn,
                                                   const std::vector<float>& query,
                                                   int k, const SearchScope& scope) {
    if (k <= 0) return {};

    // ① tenant allowlist 防 filter 注入(跨租户绕过)。
    for (const char c : scope.tenant_id) {
        const auto uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '_' || c == '-' || c == ':' || c == '.'))
            throw std::runtime_error(
                "ZvecVectorIndex: tenant_id has disallowed char (filter injection guard)");
    }

    const std::string filter = "tenant_id = '" + scope.tenant_id + "'";
    const std::string q_bytes(reinterpret_cast<const char*>(query.data()),
                              query.size() * sizeof(float));

    // P2 #7 + P2 #6: 当被排除的候选占满初始 over-fetch 窗口时,加倍 fetch_k 重试,
    // 若到达 max_fetch_k_ 上限仍未凑足 k 个且库中仍有候选,则退回 authoritative zvec_vectors 合格全集完成精排。
    const int cap = std::max(1, max_fetch_k_);
    int fetch_k = std::min(cap, std::max(k * kOverFetch, 16));
    constexpr std::size_t kSqlBatch = 500;

    std::vector<ScoredId> out;
    bool hit_fetch_cap = false;
    for (;;) {
        zvec::SearchQuery q;
        q.topk_ = fetch_k;
        q.target_.field_name_ = kVecField;
        q.target_.set_vector(q_bytes);
        q.filter_ = filter;
        auto r = coll_->Query(q);
        if (!r.has_value())
            throw std::runtime_error("ZvecVectorIndex::search_topk: " +
                                     r.error().message());
        const auto& docs = r.value();
        if (docs.empty()) return {};

        std::vector<ScoredId> cand;
        cand.reserve(docs.size());
        for (const auto& d : docs) {
            auto stmt_id = detail::decode_zvec_statement_id(d->pk(), scope.tenant_id);
            if (stmt_id) cand.push_back({std::move(*stmt_id), d->score()});
        }
        if (cand.empty()) {
            if (static_cast<int>(docs.size()) < fetch_k) return {};
            if (fetch_k >= cap) {
                hit_fetch_cap = true;
                break;
            }
            fetch_k = std::min(cap, fetch_k * 2);
            continue;
        }

        // ② SQL 精过滤 scope, 逐字对齐 SqliteBlobVectorIndex。分批防超 SQLite 参数上限。
        std::unordered_set<std::string> passed;
        const std::string scope_tail = search_scope_sql_where("s");
        for (std::size_t off = 0; off < cand.size(); off += kSqlBatch) {
            const std::size_t end = std::min(cand.size(), off + kSqlBatch);
            const std::size_t count = end - off;
            std::string sql =
                "SELECT s.id FROM statements s"
                " WHERE s.tenant_id = ?"
                "   AND s.id IN (";
            for (std::size_t i = 0; i < count; ++i) sql += (i ? ",?" : "?");
            sql += ")" + scope_tail;

            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(conn.raw(), sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
                throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::search_topk prepare");
            StmtHandle h(raw);

            int idx = 1;
            bind_sv(h.get(), idx++, scope.tenant_id);
            for (std::size_t i = off; i < end; ++i) bind_sv(h.get(), idx++, cand[i].stmt_id);
            bind_search_scope_where(h.get(), scope);

            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                std::string sid = column_text_exact(h.get(), 0);
                if (!sid.empty()) passed.insert(std::move(sid));
            }
        }

        out.clear();
        out.reserve(static_cast<std::size_t>(k));
        std::unordered_set<std::string> emitted;
        for (const auto& c : cand) {
            if (passed.count(c.stmt_id) && emitted.insert(c.stmt_id).second) {
                out.push_back(c);
                if (static_cast<int>(out.size()) >= k) break;
            }
        }
        if (static_cast<int>(out.size()) >= k ||
            static_cast<int>(docs.size()) < fetch_k) {
            break;
        }
        if (fetch_k >= cap) {
            hit_fetch_cap = true;
            break;
        }
        fetch_k = std::min(cap, fetch_k * 2);
    }
    if (hit_fetch_cap && static_cast<int>(out.size()) < k) {
        if (persistence::detail::table_exists(conn.raw(), "zvec_vectors")) {
            const std::string scope_where = search_scope_sql_where("s");
            const std::string exact_sql =
                "SELECT zv.stmt_id, zv.vector_blob "
                "FROM zvec_vectors zv "
                "JOIN statements s ON s.id = zv.stmt_id AND s.tenant_id = zv.tenant_id "
                "WHERE zv.tenant_id = :scope_tenant AND COALESCE(zv.deleted, 0) = 0" +
                scope_where +
                " UNION ALL "
                "SELECT sv.stmt_id, sv.index_vector "
                "FROM statement_vectors sv "
                "JOIN statements s ON s.id = sv.stmt_id AND s.tenant_id = sv.tenant_id "
                "WHERE sv.tenant_id = :scope_tenant "
                "  AND sv.status = 'embedded' AND sv.index_vector IS NOT NULL "
                "  AND NOT EXISTS (SELECT 1 FROM zvec_vectors zv2 "
                "                  WHERE zv2.tenant_id = sv.tenant_id "
                "                    AND zv2.stmt_id = sv.stmt_id)" +
                scope_where;
            sqlite3_stmt* eraw = nullptr;
            if (sqlite3_prepare_v2(conn.raw(), exact_sql.c_str(), -1, &eraw, nullptr) != SQLITE_OK)
                throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::search_topk exact prepare");
            StmtHandle eh(eraw);
            const int tidx = sqlite3_bind_parameter_index(eh.get(), ":scope_tenant");
            bind_sv(eh.get(), tidx, scope.tenant_id);
            bind_search_scope_where(eh.get(), scope);
            std::vector<ScoredId> exact;
            while (sqlite3_step(eh.get()) == SQLITE_ROW) {
                std::string sid = column_text_exact(eh.get(), 0);
                const void* bp = sqlite3_column_blob(eh.get(), 1);
                const int bb = sqlite3_column_bytes(eh.get(), 1);
                if (bp == nullptr || bb <= 0) continue;
                std::string blob(static_cast<const char*>(bp), static_cast<std::size_t>(bb));
                exact.push_back({std::move(sid), cosine(query, from_blob(blob))});
            }
            std::sort(exact.begin(), exact.end(),
                      [](const ScoredId& a, const ScoredId& b) { return a.score > b.score; });
            if (static_cast<int>(exact.size()) > k) {
                exact.resize(static_cast<std::size_t>(k));
            }
            return exact;
        }
        auto exact = SqliteBlobVectorIndex().search_topk(conn, query, k, scope);
        if (!exact.empty()) {
            return exact;
        }
    }
    return out;
}

void ZvecVectorIndex::remove(persistence::Connection& conn,
                             std::string_view stmt_id,
                             std::string_view tenant_id) {
    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    std::optional<persistence::TransactionGuard> tx_guard;
    if (has_zvec_table) {
        tx_guard.emplace(conn);
        const char* sql =
            "INSERT INTO zvec_vectors(tenant_id, stmt_id, vector_blob, deleted) "
            "VALUES(?1, ?2, X'', 1) "
            "ON CONFLICT(tenant_id, stmt_id) DO UPDATE SET "
            "vector_blob=X'', deleted=1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::remove zvec_vectors prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, stmt_id);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::remove zvec_vectors step");
    }

    // Delete both the v1 tenant key and the pre-v1 global alias during rolling
    // upgrades. The latter may represent only one of several colliding tenants.
    std::vector<std::string> pks{
        detail::encode_zvec_primary_key(tenant_id, stmt_id), std::string(stmt_id)};
    auto r = coll_->Delete(pks);
    if (!r.has_value())
        throw std::runtime_error("ZvecVectorIndex::remove: " + r.error().message());
    if (tx_guard.has_value()) {
        tx_guard->commit();
    }
}

}  // namespace starling::vector
