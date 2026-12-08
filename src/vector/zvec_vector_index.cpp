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
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>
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
// Pinned zvec v0.5.0 enforces a hard upper bound of 100,000 on SearchQuery::topk_.
constexpr int kZvecMaxTopK = 100000;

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

void validate_tenant_filter_id(std::string_view tenant_id) {
    for (const char c : tenant_id) {
        const auto uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '_' || c == '-' || c == ':' || c == '.'))
            throw std::runtime_error(
                "ZvecVectorIndex: tenant_id has disallowed char (filter injection guard)");
    }
}

std::unordered_set<std::string> filter_statement_ids_by_scope(
        sqlite3* db, const SearchScope& scope, const std::vector<ScoredId>& cand,
        std::size_t batch_size, const char* err_ctx) {
    std::unordered_set<std::string> passed;
    const std::string scope_tail = search_scope_sql_where("s");
    const bool has_zvec_deleted =
        persistence::detail::table_exists(db, "zvec_vectors") &&
        persistence::detail::column_exists(db, "zvec_vectors", "deleted");
    const std::string tombstone_guard = has_zvec_deleted
        ? " AND NOT EXISTS (SELECT 1 FROM zvec_vectors zv "
          "                 WHERE zv.tenant_id = s.tenant_id AND zv.stmt_id = s.id "
          "                   AND COALESCE(zv.deleted, 0) = 1)"
        : "";
    for (std::size_t off = 0; off < cand.size(); off += batch_size) {
        const std::size_t end = std::min(cand.size(), off + batch_size);
        const std::size_t count = end - off;
        std::string sql =
            "SELECT s.id FROM statements s"
            " WHERE s.tenant_id = ?"
            "   AND s.id IN (";
        for (std::size_t i = 0; i < count; ++i) sql += (i ? ",?" : "?");
        sql += ")" + scope_tail + tombstone_guard;

        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, err_ctx);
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
    return passed;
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
    std::lock_guard<std::mutex> write_lock(write_mu_);
    if (static_cast<int>(vec.size()) != dim_)
        throw std::runtime_error("ZvecVectorIndex::insert: vector dim mismatch (got " +
                                 std::to_string(vec.size()) + ", expect " +
                                 std::to_string(dim_) + ")");
    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    const bool has_deleted_col =
        has_zvec_table && persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");
    const std::string encoded_pk = detail::encode_zvec_primary_key(tenant_id, stmt_id);
    const bool has_legacy_alias = (std::string_view(encoded_pk) != stmt_id);

    // Acquire SQLite BEGIN IMMEDIATE write lock BEFORE Fetch so concurrent writers
    // serialize prior-state inspection, zvec mutation, and SQLite commit.
    std::optional<persistence::TransactionGuard> tx_guard;
    if (has_zvec_table) {
        tx_guard.emplace(conn);
    }

    // Inspect prior state BEFORE mutating SQLite or zvec so Case A (existing
    // encoded_pk) can remove the legacy alias before overwriting encoded_pk,
    // and Case B (bare-only legacy) can cleanly roll back on failed cleanup.
    bool has_prev_scoped = false;
    std::optional<zvec::Doc> prev_bare;
    if (has_legacy_alias) {
        const std::vector<std::string> fetch_pks{encoded_pk, std::string(stmt_id)};
        auto fetch = coll_->Fetch(fetch_pks, std::nullopt, /*include_vector=*/true);
        if (fetch.has_value()) {
            const auto& docs_map = fetch.value();
            if (const auto it = docs_map.find(encoded_pk);
                it != docs_map.end() && it->second != nullptr) {
                has_prev_scoped = true;
            }
            if (const auto it = docs_map.find(std::string(stmt_id));
                it != docs_map.end() && it->second != nullptr) {
                prev_bare = *it->second;
            }
        } else if (fetch.error().code() == zvec::StatusCode::NOT_FOUND) {
            // Absent; nothing to preserve.
        } else if (fetch.error().code() == zvec::StatusCode::NOT_SUPPORTED) {
            if (has_zvec_table) {
                const char* prior_sql = has_deleted_col
                    ? "SELECT vector_blob FROM zvec_vectors "
                      "WHERE tenant_id=?1 AND stmt_id=?2 AND COALESCE(deleted, 0)=0 LIMIT 1"
                    : "SELECT vector_blob FROM zvec_vectors "
                      "WHERE tenant_id=?1 AND stmt_id=?2 LIMIT 1";
                sqlite3_stmt* prow = nullptr;
                if (sqlite3_prepare_v2(conn.raw(), prior_sql, -1, &prow, nullptr) != SQLITE_OK)
                    throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::insert prior select prepare");
                StmtHandle ph(prow);
                bind_sv(ph.get(), 1, tenant_id);
                bind_sv(ph.get(), 2, stmt_id);
                if (sqlite3_step(ph.get()) == SQLITE_ROW) {
                    const void* bp = sqlite3_column_blob(ph.get(), 0);
                    const int bb = sqlite3_column_bytes(ph.get(), 0);
                    if (bp != nullptr && bb > 0) {
                        std::string blob(static_cast<const char*>(bp), static_cast<std::size_t>(bb));
                        const std::vector<float> old_vec = from_blob(blob);
                        if (static_cast<int>(old_vec.size()) == dim_) {
                            has_prev_scoped = true;
                        }
                    }
                }
            }
        } else {
            throw std::runtime_error("ZvecVectorIndex::insert fetch prior: " +
                                     fetch.error().message());
        }
    }

    if (has_zvec_table) {
        const char* sql = has_deleted_col
            ? "INSERT INTO zvec_vectors(tenant_id, stmt_id, vector_blob, deleted) "
              "VALUES(?1, ?2, ?3, 0) "
              "ON CONFLICT(tenant_id, stmt_id) DO UPDATE SET "
              "vector_blob=excluded.vector_blob, deleted=0"
            : "INSERT INTO zvec_vectors(tenant_id, stmt_id, vector_blob) "
              "VALUES(?1, ?2, ?3) "
              "ON CONFLICT(tenant_id, stmt_id) DO UPDATE SET "
              "vector_blob=excluded.vector_blob";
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

    auto upsert_scoped = [&]() {
        zvec::Doc doc;
        doc.set_pk(encoded_pk);
        doc.set<std::string>("tenant_id", std::string(tenant_id));
        doc.set<std::vector<float>>(kVecField, vec);
        std::vector<zvec::Doc> docs{std::move(doc)};
        auto r = coll_->Upsert(docs);
        if (!r.has_value())
            throw std::runtime_error("ZvecVectorIndex::insert: " + r.error().message());
        const auto& upsert_statuses = r.value();
        if (upsert_statuses.size() != docs.size() || !upsert_statuses[0].ok()) {
            const std::string err_detail = upsert_statuses.empty()
                ? "empty write results"
                : upsert_statuses[0].message();
            throw std::runtime_error("ZvecVectorIndex::insert: " + err_detail);
        }
    };

    auto delete_legacy_alias = [&]() -> std::optional<std::string> {
        std::vector<std::string> legacy_pks{std::string(stmt_id)};
        auto cleanup = coll_->Delete(legacy_pks);
        if (!cleanup.has_value()) {
            return cleanup.error().message();
        }
        const auto& cleanup_statuses = cleanup.value();
        if (cleanup_statuses.size() != legacy_pks.size() ||
            (!cleanup_statuses[0].ok() &&
             cleanup_statuses[0].code() != zvec::StatusCode::NOT_FOUND)) {
            return cleanup_statuses.empty()
                ? std::string("empty write results")
                : cleanup_statuses[0].message();
        }
        return std::nullopt;
    };

    // Pre-v1 stores used bare stmt_id as the global PK.
    // Case A (encoded_pk already exists): delete bare alias FIRST so a failed
    // delete leaves encoded_pk untouched without needing a compensating Upsert,
    // then Upsert encoded_pk.
    // Case B (bare-only legacy or no alias): Upsert encoded_pk FIRST so a failed
    // upsert leaves bare_pk intact and searchable, then delete bare alias and
    // verify rollback on failure.
    if (has_legacy_alias && has_prev_scoped) {
        if (const auto cleanup_err = delete_legacy_alias(); cleanup_err.has_value()) {
            throw std::runtime_error("ZvecVectorIndex::insert legacy-key cleanup: " + *cleanup_err);
        }
        upsert_scoped();
    } else {
        upsert_scoped();
        if (has_legacy_alias) {
            if (const auto cleanup_err = delete_legacy_alias(); cleanup_err.has_value()) {
                auto undo = coll_->Delete(std::vector<std::string>{encoded_pk});
                const bool undo_ok = undo.has_value() && !undo.value().empty() &&
                    (undo.value()[0].ok() ||
                     undo.value()[0].code() == zvec::StatusCode::NOT_FOUND);
                if (!undo_ok) {
                    std::string rollback_detail = !undo.has_value()
                        ? ("undo delete: " + undo.error().message())
                        : (undo.value().empty()
                               ? "undo delete: empty write results"
                               : ("undo delete: " + undo.value()[0].message()));
                    bool restore_ok = false;
                    if (prev_bare.has_value()) {
                        const auto bare_tenant = prev_bare->get<std::string>("tenant_id");
                        const auto bare_vec = prev_bare->get<std::vector<float>>(kVecField);
                        if ((!bare_tenant.has_value() || *bare_tenant == tenant_id) &&
                            bare_vec.has_value() &&
                            static_cast<int>(bare_vec->size()) == dim_) {
                            zvec::Doc fallback_doc;
                            fallback_doc.set_pk(encoded_pk);
                            fallback_doc.set<std::string>("tenant_id", std::string(tenant_id));
                            fallback_doc.set<std::vector<float>>(kVecField, *bare_vec);
                            std::vector<zvec::Doc> restore_bare{std::move(fallback_doc)};
                            auto res = coll_->Upsert(restore_bare);
                            restore_ok = res.has_value() && !res.value().empty() &&
                                         res.value()[0].ok();
                            if (!restore_ok) {
                                rollback_detail += "; restore bare vector: ";
                                if (!res.has_value()) {
                                    rollback_detail += res.error().message();
                                } else if (res.value().empty()) {
                                    rollback_detail += "empty write results";
                                } else {
                                    rollback_detail += res.value()[0].message();
                                }
                            }
                        } else {
                            rollback_detail += "; prior bare vector incompatible for restore";
                        }
                    } else {
                        rollback_detail += "; no prior bare vector to restore";
                    }
                    if (!restore_ok) {
                        throw std::runtime_error(
                            "ZvecVectorIndex::insert legacy-key cleanup: " + *cleanup_err +
                            " (rollback failed: " + rollback_detail + ")");
                    }
                }
                throw std::runtime_error(
                    "ZvecVectorIndex::insert legacy-key cleanup: " + *cleanup_err);
            }
        }
    }

    if (tx_guard.has_value()) {
        tx_guard->commit();
    }
}

std::vector<ScoredId> ZvecVectorIndex::search_topk(persistence::Connection& conn,
                                                   const std::vector<float>& query,
                                                   int k, const SearchScope& scope) {
    if (k <= 0) return {};

    // ① tenant allowlist 防 filter 注入(跨租户绕过)。
    validate_tenant_filter_id(scope.tenant_id);

    const std::string filter = "tenant_id = '" + scope.tenant_id + "'";
    const std::string q_bytes(reinterpret_cast<const char*>(query.data()),
                              query.size() * sizeof(float));

    // P2 #7 + P2 #6: 当被排除的候选占满初始 over-fetch 窗口时,加倍 fetch_k 重试,
    // 若到达 max_fetch_k_ 上限仍未凑足 k 个且库中仍有候选,则退回 authoritative zvec_vectors 合格全集完成精排。
    const int cap = std::clamp(max_fetch_k_, 1, kZvecMaxTopK);
    const std::int64_t desired_fetch =
        std::max<std::int64_t>(static_cast<std::int64_t>(k) * kOverFetch, 16);
    int fetch_k = static_cast<int>(
        std::min(static_cast<std::int64_t>(cap), desired_fetch));
    constexpr std::size_t kSqlBatch = 500;

    std::vector<ScoredId> out;
    bool hit_fetch_cap = false;
    for (;;) {
        zvec::SearchQuery q;
        q.topk_ = std::min(fetch_k, kZvecMaxTopK);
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
            if (stmt_id) {
                cand.push_back({std::move(*stmt_id), 1.0 - static_cast<double>(d->score())});
            }
        }
        if (cand.empty()) {
            if (static_cast<int>(docs.size()) < fetch_k) return {};
            if (fetch_k >= cap) {
                hit_fetch_cap = true;
                break;
            }
            fetch_k = (fetch_k > cap / 2) ? cap : (fetch_k * 2);
            continue;
        }

        // ② SQL 精过滤 scope, 逐字对齐 SqliteBlobVectorIndex。分批防超 SQLite 参数上限。
        const auto passed = filter_statement_ids_by_scope(
            conn.raw(), scope, cand, kSqlBatch, "ZvecVectorIndex::search_topk prepare");

        out.clear();
        out.reserve(std::min(static_cast<std::size_t>(k), cand.size()));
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
        fetch_k = (fetch_k > cap / 2) ? cap : (fetch_k * 2);
    }
    if (hit_fetch_cap && static_cast<int>(out.size()) < k) {
        const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
        const bool has_deleted_col =
            has_zvec_table && persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");
        std::unordered_set<std::string> zv_all_ids;
        std::unordered_set<std::string> sv_all_ids;
        std::unordered_set<std::string> exact_ids;
        std::vector<ScoredId> exact;
        if (has_zvec_table) {
            {
                sqlite3_stmt* zraw = nullptr;
                if (sqlite3_prepare_v2(conn.raw(),
                                       "SELECT stmt_id FROM zvec_vectors WHERE tenant_id = ?1",
                                       -1, &zraw, nullptr) != SQLITE_OK) {
                    throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::search_topk zvec ids");
                }
                StmtHandle zh(zraw);
                bind_sv(zh.get(), 1, scope.tenant_id);
                while (sqlite3_step(zh.get()) == SQLITE_ROW) {
                    std::string sid = column_text_exact(zh.get(), 0);
                    if (!sid.empty()) zv_all_ids.insert(std::move(sid));
                }
            }
            const std::string scope_where = search_scope_sql_where("s");
            const std::string deleted_pred =
                has_deleted_col ? " AND COALESCE(zv.deleted, 0) = 0" : "";
            const std::string exact_sql =
                "SELECT zv.stmt_id, zv.vector_blob "
                "FROM zvec_vectors zv "
                "JOIN statements s ON s.id = zv.stmt_id AND s.tenant_id = zv.tenant_id "
                "WHERE zv.tenant_id = :scope_tenant" +
                deleted_pred + scope_where +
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
            while (sqlite3_step(eh.get()) == SQLITE_ROW) {
                std::string sid = column_text_exact(eh.get(), 0);
                const void* bp = sqlite3_column_blob(eh.get(), 1);
                const int bb = sqlite3_column_bytes(eh.get(), 1);
                if (bp == nullptr || bb <= 0) continue;
                std::string blob(static_cast<const char*>(bp), static_cast<std::size_t>(bb));
                if (exact_ids.insert(sid).second) {
                    exact.push_back({std::move(sid), cosine(query, from_blob(blob))});
                }
            }
        } else {
            exact = SqliteBlobVectorIndex().search_topk(conn, query, k, scope);
            for (const auto& item : exact) {
                exact_ids.insert(item.stmt_id);
            }
            sqlite3_stmt* sraw = nullptr;
            if (sqlite3_prepare_v2(conn.raw(),
                                   "SELECT stmt_id FROM statement_vectors "
                                   "WHERE tenant_id = ?1 AND status = 'embedded'",
                                   -1, &sraw, nullptr) != SQLITE_OK) {
                throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::search_topk sv ids");
            }
            StmtHandle sh(sraw);
            bind_sv(sh.get(), 1, scope.tenant_id);
            while (sqlite3_step(sh.get()) == SQLITE_ROW) {
                std::string sid = column_text_exact(sh.get(), 0);
                if (!sid.empty()) sv_all_ids.insert(std::move(sid));
            }
        }

        // Also scan the external zvec collection beyond `cap` so external-only
        // vectors without SQL mirror rows remain searchable (while zvec_vectors
        // tombstones still suppress resurrected deletions).
        constexpr int kMaxExternalScanK = kZvecMaxTopK;
        const int doubled_cap = (cap > kMaxExternalScanK / 2) ? kMaxExternalScanK : (cap * 2);
        int ext_k = std::min(kMaxExternalScanK, std::max(doubled_cap, 1024));
        std::unordered_map<std::string, double> ext_candidates;
        for (;;) {
            zvec::SearchQuery eq;
            eq.topk_ = std::min(ext_k, kZvecMaxTopK);
            eq.target_.field_name_ = kVecField;
            eq.target_.set_vector(q_bytes);
            eq.filter_ = filter;
            auto er = coll_->Query(eq);
            if (!er.has_value())
                throw std::runtime_error("ZvecVectorIndex::search_topk external scan: " +
                                         er.error().message());
            const auto& edocs = er.value();
            ext_candidates.clear();
            for (const auto& d : edocs) {
                auto stmt_id = detail::decode_zvec_statement_id(d->pk(), scope.tenant_id);
                if (!stmt_id || stmt_id->empty()) continue;
                if (zv_all_ids.contains(*stmt_id) || sv_all_ids.contains(*stmt_id) ||
                    exact_ids.contains(*stmt_id)) {
                    continue;
                }
                const double score = 1.0 - static_cast<double>(d->score());
                auto [it, inserted] = ext_candidates.emplace(*stmt_id, score);
                if (!inserted && score > it->second) {
                    it->second = score;
                }
            }
            if (static_cast<int>(edocs.size()) < ext_k || ext_k >= kMaxExternalScanK) {
                break;
            }
            ext_k = (ext_k > kMaxExternalScanK / 2) ? kMaxExternalScanK : (ext_k * 2);
        }
        if (!ext_candidates.empty()) {
            std::vector<ScoredId> ext_list;
            ext_list.reserve(ext_candidates.size());
            for (const auto& [sid, sc] : ext_candidates) {
                ext_list.push_back({sid, sc});
            }
            const auto ext_passed = filter_statement_ids_by_scope(
                conn.raw(), scope, ext_list, kSqlBatch,
                "ZvecVectorIndex::search_topk external filter");
            for (auto& ec : ext_list) {
                if (ext_passed.contains(ec.stmt_id) && exact_ids.insert(ec.stmt_id).second) {
                    exact.push_back(std::move(ec));
                }
            }
        }
        std::sort(exact.begin(), exact.end(),
                  [](const ScoredId& a, const ScoredId& b) { return a.score > b.score; });
        if (static_cast<int>(exact.size()) > k) {
            exact.resize(static_cast<std::size_t>(k));
        }
        if (!exact.empty()) {
            return exact;
        }
    }
    return out;
}

std::size_t ZvecVectorIndex::clear_tenant_external(
        std::string_view tenant_id,
        std::size_t* failed_out,
        const std::unordered_set<std::string>* skip_stmt_ids) {
    std::lock_guard<std::mutex> write_lock(write_mu_);
    validate_tenant_filter_id(tenant_id);
    if (dim_ <= 0) return 0;

    const std::string filter = "tenant_id = '" + std::string(tenant_id) + "'";
    std::vector<float> dummy(static_cast<std::size_t>(dim_), 0.0f);
    dummy[0] = 1.0f;
    const std::string q_bytes(reinterpret_cast<const char*>(dummy.data()),
                              dummy.size() * sizeof(float));

    std::size_t removed = 0;
    std::unordered_set<std::string> attempted_pks;
    std::unordered_set<std::string> failed_keys;
    int batch_k = 4096;
    for (;;) {
        zvec::SearchQuery q;
        q.topk_ = std::min(batch_k, kZvecMaxTopK);
        q.target_.field_name_ = kVecField;
        q.target_.set_vector(q_bytes);
        q.filter_ = filter;
        auto r = coll_->Query(q);
        if (!r.has_value()) {
            if (failed_out != nullptr) {
                *failed_out += failed_keys.size() + 1U;
                return removed;
            }
            throw std::runtime_error("ZvecVectorIndex::clear_tenant_external: " +
                                     r.error().message());
        }
        const auto& docs = r.value();
        if (docs.empty()) break;

        std::vector<std::string> pks;
        pks.reserve(docs.size());
        for (const auto& d : docs) {
            std::string pk(d->pk());
            if (skip_stmt_ids != nullptr && !skip_stmt_ids->empty()) {
                if (const auto sid = detail::decode_zvec_statement_id(pk, tenant_id);
                    sid.has_value() && skip_stmt_ids->contains(*sid)) {
                    continue;
                }
            }
            if (!failed_keys.contains(pk) && attempted_pks.insert(pk).second) {
                pks.push_back(std::move(pk));
            }
        }
        if (pks.empty()) {
            if (static_cast<int>(docs.size()) >= batch_k && batch_k < kZvecMaxTopK) {
                batch_k = (batch_k > kZvecMaxTopK / 2) ? kZvecMaxTopK : (batch_k * 2);
                continue;
            }
            break;
        }
        auto del = coll_->Delete(pks);
        if (!del.has_value()) {
            if (failed_out != nullptr) {
                *failed_out += failed_keys.size() + pks.size();
                return removed;
            }
            throw std::runtime_error("ZvecVectorIndex::clear_tenant_external delete: " +
                                     del.error().message());
        }
        const auto& statuses = del.value();
        for (std::size_t i = 0; i < pks.size(); ++i) {
            if (i < statuses.size()) {
                if (statuses[i].ok()) {
                    ++removed;
                } else if (statuses[i].code() != zvec::StatusCode::NOT_FOUND) {
                    failed_keys.insert(pks[i]);
                }
            } else {
                failed_keys.insert(pks[i]);
            }
        }
    }
    if (!failed_keys.empty()) {
        if (failed_out != nullptr) {
            *failed_out += failed_keys.size();
        } else {
            throw std::runtime_error(
                "ZvecVectorIndex::clear_tenant_external: failed to delete " +
                std::to_string(failed_keys.size()) + " external vector key(s)");
        }
    }
    return removed;
}

void ZvecVectorIndex::remove(persistence::Connection& conn,
                             std::string_view stmt_id,
                             std::string_view tenant_id) {
    std::lock_guard<std::mutex> write_lock(write_mu_);
    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    const bool has_deleted_col =
        has_zvec_table && persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");
    std::optional<persistence::TransactionGuard> tx_guard;
    if (has_zvec_table) {
        tx_guard.emplace(conn);
        const char* sql = has_deleted_col
            ? "INSERT INTO zvec_vectors(tenant_id, stmt_id, vector_blob, deleted) "
              "VALUES(?1, ?2, X'', 1) "
              "ON CONFLICT(tenant_id, stmt_id) DO UPDATE SET "
              "vector_blob=X'', deleted=1"
            : "DELETE FROM zvec_vectors WHERE tenant_id=?1 AND stmt_id=?2";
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
    if (tx_guard.has_value()) {
        tx_guard->commit();
    }
    if (!r.has_value())
        throw std::runtime_error("ZvecVectorIndex::remove: " + r.error().message());
    const auto& statuses = r.value();
    for (std::size_t i = 0; i < pks.size(); ++i) {
        if (i >= statuses.size()) {
            throw std::runtime_error("ZvecVectorIndex::remove: incomplete delete status list");
        }
        if (!statuses[i].ok() && statuses[i].code() != zvec::StatusCode::NOT_FOUND) {
            throw std::runtime_error("ZvecVectorIndex::remove (" + pks[i] + "): " +
                                     statuses[i].message());
        }
    }
}

}  // namespace starling::vector
