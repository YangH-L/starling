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
#include <cmath>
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
constexpr const char* kStmtIdField = "stmt_id";
// KNN over-fetch 倍数:zvec 多取候选,SQL scope 精过滤后取 k(候选被 holder/state
// 精过滤掉时仍尽量凑足 k)。
constexpr int kOverFetch = 4;
// Pinned zvec v0.5.0 enforces a hard upper bound of 100,000 on SearchQuery::topk_.
constexpr int kZvecMaxTopK = 100000;
constexpr double kDriftTolerance = 1e-4;

zvec::CollectionSchema make_schema(int dim) {
    zvec::CollectionSchema schema("starling_vectors");
    // tenant_id:粗过滤属性(zvec filter,InvertIndex 加速)。
    schema.add_field(std::make_shared<zvec::FieldSchema>(
        "tenant_id", zvec::DataType::STRING, /*nullable=*/false,
        std::make_shared<zvec::InvertIndexParams>(false)));
    // stmt_id:可选标量字段,供 sh2_ 哈希主键精确反解原始 statement_id。
    schema.add_field(std::make_shared<zvec::FieldSchema>(
        kStmtIdField, zvec::DataType::STRING, /*nullable=*/true, nullptr));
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
        sqlite3* db, const SearchScope& scope, const std::vector<std::string>& ids,
        std::size_t batch_size, const char* err_ctx) {
    std::unordered_set<std::string> passed;
    if (ids.empty()) return passed;
    const std::string scope_tail = search_scope_sql_where("s");
    const bool has_zvec_deleted =
        persistence::detail::table_exists(db, "zvec_vectors") &&
        persistence::detail::column_exists(db, "zvec_vectors", "deleted");
    const std::string tombstone_guard = has_zvec_deleted
        ? " AND NOT EXISTS (SELECT 1 FROM zvec_vectors zv "
          "                 WHERE zv.tenant_id = s.tenant_id AND zv.stmt_id = s.id "
          "                   AND COALESCE(zv.deleted, 0) = 1)"
        : "";
    for (std::size_t off = 0; off < ids.size(); off += batch_size) {
        const std::size_t end = std::min(ids.size(), off + batch_size);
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
        for (std::size_t i = off; i < end; ++i) bind_sv(h.get(), idx++, ids[i]);
        bind_search_scope_where(h.get(), scope);

        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            std::string sid = column_text_exact(h.get(), 0);
            if (!sid.empty()) passed.insert(std::move(sid));
        }
    }
    return passed;
}

std::unordered_map<std::string, double> fetch_zvec_vectors_scores(
        sqlite3* db,
        std::string_view tenant_id,
        bool has_deleted_col,
        const std::vector<std::string>& stmt_ids,
        const std::vector<float>& query,
        std::size_t batch_size,
        const char* err_ctx) {
    std::unordered_map<std::string, double> scores;
    if (stmt_ids.empty()) return scores;
    const std::string deleted_pred =
        has_deleted_col ? " AND COALESCE(deleted, 0) = 0" : "";
    for (std::size_t off = 0; off < stmt_ids.size(); off += batch_size) {
        const std::size_t end = std::min(stmt_ids.size(), off + batch_size);
        const std::size_t count = end - off;
        std::string sql =
            "SELECT stmt_id, vector_blob FROM zvec_vectors "
            "WHERE tenant_id = ?" + deleted_pred + " AND stmt_id IN (";
        for (std::size_t i = 0; i < count; ++i) sql += (i ? ",?" : "?");
        sql += ")";

        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, err_ctx);
        StmtHandle h(raw);

        int idx = 1;
        bind_sv(h.get(), idx++, tenant_id);
        for (std::size_t i = off; i < end; ++i) bind_sv(h.get(), idx++, stmt_ids[i]);

        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            std::string sid = column_text_exact(h.get(), 0);
            const void* bp = sqlite3_column_blob(h.get(), 1);
            const int bb = sqlite3_column_bytes(h.get(), 1);
            if (sid.empty() || bp == nullptr || bb <= 0) continue;
            std::string blob(static_cast<const char*>(bp), static_cast<std::size_t>(bb));
            scores[std::move(sid)] = cosine(query, from_blob(blob));
        }
    }
    return scores;
}

bool has_any_live_zvec_vectors(sqlite3* db, std::string_view tenant_id, bool has_deleted_col) {
    const char* sql = has_deleted_col
        ? "SELECT 1 FROM zvec_vectors WHERE tenant_id = ?1 AND COALESCE(deleted, 0) = 0 LIMIT 1"
        : "SELECT 1 FROM zvec_vectors WHERE tenant_id = ?1 LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "ZvecVectorIndex::has_any_live_zvec_vectors prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant_id);
    return sqlite3_step(h.get()) == SQLITE_ROW;
}

zvec::Doc make_zvec_doc(std::string pk_val,
                        std::string_view tenant_id,
                        std::string_view stmt_id,
                        const std::vector<float>& v,
                        bool include_stmt_id_field) {
    zvec::Doc doc;
    doc.set_pk(std::move(pk_val));
    doc.set<std::string>("tenant_id", std::string(tenant_id));
    if (include_stmt_id_field) {
        doc.set<std::string>(kStmtIdField, std::string(stmt_id));
    }
    doc.set<std::vector<float>>(kVecField, v);
    return doc;
}

class TxHookRegistry {
public:
    static TxHookRegistry& instance() {
        static TxHookRegistry* reg = new TxHookRegistry();
        return *reg;
    }

    void attach(sqlite3* db, ZvecVectorIndex* idx) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(db);
        if (it == entries_.end()) {
            std::vector<ZvecVectorIndex*> listeners{idx};
            (void)sqlite3_commit_hook(db, &commit_trampoline, db);
            (void)sqlite3_rollback_hook(db, &rollback_trampoline, db);
            entries_.emplace(db, std::move(listeners));
            return;
        }
        auto& vec = it->second;
        if (std::find(vec.begin(), vec.end(), idx) == vec.end()) {
            vec.push_back(idx);
        }
    }

    void detach_index(ZvecVectorIndex* idx, const std::vector<sqlite3*>& dbs) {
        std::lock_guard<std::mutex> lk(mu_);
        for (sqlite3* db : dbs) {
            auto it = entries_.find(db);
            if (it == entries_.end()) continue;
            auto& vec = it->second;
            vec.erase(std::remove(vec.begin(), vec.end(), idx), vec.end());
            if (vec.empty()) {
                (void)sqlite3_commit_hook(db, nullptr, nullptr);
                (void)sqlite3_rollback_hook(db, nullptr, nullptr);
                entries_.erase(it);
            }
        }
    }

private:
    static int commit_trampoline(void* arg) {
        sqlite3* db = static_cast<sqlite3*>(arg);
        auto& self = instance();
        std::lock_guard<std::mutex> lk(self.mu_);
        auto it = self.entries_.find(db);
        if (it == self.entries_.end()) return 0;
        std::vector<ZvecVectorIndex*> listeners = std::move(it->second);
        self.entries_.erase(it);
        (void)sqlite3_commit_hook(db, nullptr, nullptr);
        (void)sqlite3_rollback_hook(db, nullptr, nullptr);
        for (ZvecVectorIndex* idx : listeners) {
            idx->on_outer_tx_commit(db);
        }
        return 0;
    }

    static void rollback_trampoline(void* arg) {
        sqlite3* db = static_cast<sqlite3*>(arg);
        auto& self = instance();
        std::lock_guard<std::mutex> lk(self.mu_);
        auto it = self.entries_.find(db);
        if (it == self.entries_.end()) return;
        std::vector<ZvecVectorIndex*> listeners = std::move(it->second);
        self.entries_.erase(it);
        (void)sqlite3_commit_hook(db, nullptr, nullptr);
        (void)sqlite3_rollback_hook(db, nullptr, nullptr);
        for (ZvecVectorIndex* idx : listeners) {
            idx->on_outer_tx_rollback(db);
        }
    }

    std::mutex mu_;
    std::unordered_map<sqlite3*, std::vector<ZvecVectorIndex*>> entries_;
};

}  // namespace

ZvecVectorIndex::ZvecVectorIndex(const std::string& store_path, int dimension)
    : dim_(dimension) {
    auto schema = make_schema(dimension);
    auto created =
        zvec::Collection::CreateAndOpen(store_path, schema, zvec::CollectionOptions{});
    if (created.has_value()) {
        coll_ = std::move(created).value();
        has_stmt_id_field_ = true;
        return;
    }
    // 已存在 → Open(重启复用)。
    auto opened = zvec::Collection::Open(store_path, zvec::CollectionOptions{});
    if (!opened.has_value())
        throw std::runtime_error("ZvecVectorIndex: open '" + store_path +
                                 "' failed: " + opened.error().message());
    coll_ = std::move(opened).value();
    const auto schema_res = coll_->Schema();
    has_stmt_id_field_ =
        schema_res.has_value() && schema_res.value().has_field(kStmtIdField);
}

ZvecVectorIndex::~ZvecVectorIndex() {
    std::vector<sqlite3*> dbs;
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        dbs.reserve(outer_tx_undos_.size());
        for (const auto& [db, entries] : outer_tx_undos_) {
            (void)entries;
            dbs.push_back(db);
        }
    }
    if (!dbs.empty()) {
        TxHookRegistry::instance().detach_index(this, dbs);
    }
}

void ZvecVectorIndex::on_outer_tx_commit(sqlite3* db) noexcept {
    try {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        outer_tx_undos_.erase(db);
    } catch (...) {
    }
}

void ZvecVectorIndex::on_outer_tx_rollback(sqlite3* db) noexcept {
    try {
        std::lock_guard<std::mutex> write_lock(write_mu_);
        std::vector<OuterTxUndoEntry> undos;
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            auto it = outer_tx_undos_.find(db);
            if (it == outer_tx_undos_.end()) return;
            undos = std::move(it->second);
            outer_tx_undos_.erase(it);
        }
        for (auto it = undos.rbegin(); it != undos.rend(); ++it) {
            const auto& u = *it;
            bool restored_scoped = false;
            if (u.prev_scoped_vec.has_value()) {
                std::vector<zvec::Doc> docs{make_zvec_doc(
                    u.encoded_pk, u.tenant_id, u.stmt_id, *u.prev_scoped_vec, has_stmt_id_field_)};
                auto res = coll_->Upsert(docs);
                restored_scoped =
                    res.has_value() && !res.value().empty() && res.value()[0].ok();
            } else {
                auto del = coll_->Delete(std::vector<std::string>{u.encoded_pk});
                restored_scoped = del.has_value() && !del.value().empty() &&
                                  (del.value()[0].ok() ||
                                   del.value()[0].code() == zvec::StatusCode::NOT_FOUND);
            }
            if (u.deleted_bare && u.prev_bare_vec.has_value()) {
                std::vector<zvec::Doc> bdocs{make_zvec_doc(
                    u.stmt_id, u.tenant_id, u.stmt_id, *u.prev_bare_vec, has_stmt_id_field_)};
                (void)coll_->Upsert(bdocs);
            }
            std::lock_guard<std::mutex> state_lock(state_mu_);
            if (restored_scoped) {
                quarantined_pks_.erase(u.encoded_pk);
            } else {
                quarantined_pks_[u.encoded_pk] = u.prev_scoped_vec;
            }
        }
    } catch (...) {
    }
}

void ZvecVectorIndex::insert(persistence::Connection& conn,
                             std::string_view stmt_id, std::string_view tenant_id,
                             const std::vector<float>& vec) {
    if (static_cast<int>(vec.size()) != dim_)
        throw std::runtime_error("ZvecVectorIndex::insert: vector dim mismatch (got " +
                                 std::to_string(vec.size()) + ", expect " +
                                 std::to_string(dim_) + ")");
    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    const bool has_deleted_col =
        has_zvec_table && persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");
    const bool in_outer_tx = has_zvec_table && (sqlite3_get_autocommit(conn.raw()) == 0);
    const std::string encoded_pk = detail::encode_zvec_primary_key(tenant_id, stmt_id);
    const bool has_legacy_alias =
        (std::string_view(encoded_pk) != stmt_id) && detail::is_valid_zvec_pk(stmt_id);

    // Uniform lock order everywhere: SQLite write lock FIRST, write_mu_ SECOND
    // (prevents AB-BA deadlock when callers invoke insert/remove inside an outer tx).
    std::optional<persistence::TransactionGuard> tx_guard;
    if (has_zvec_table) {
        tx_guard.emplace(conn);
    }
    {
    std::lock_guard<std::mutex> write_lock(write_mu_);

    // Inspect prior state BEFORE mutating SQLite or zvec so failed legacy-alias
    // cleanup or SQLite commit can restore or quarantine encoded_pk accurately.
    std::optional<std::vector<float>> prev_scoped_vec;
    std::optional<std::vector<float>> prev_bare_vec;
    bool bare_belongs_to_other_tenant = false;
    bool bare_may_exist = false;
    bool has_quarantined_prior = false;
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        if (const auto qit = quarantined_pks_.find(encoded_pk); qit != quarantined_pks_.end()) {
            has_quarantined_prior = true;
            prev_scoped_vec = qit->second;
        }
    }
    {
        std::vector<std::string> fetch_pks{encoded_pk};
        if (has_legacy_alias) {
            fetch_pks.emplace_back(stmt_id);
        }
        auto fetch = coll_->Fetch(fetch_pks, std::nullopt, /*include_vector=*/true);
        if (fetch.has_value()) {
            const auto& docs_map = fetch.value();
            if (!has_quarantined_prior) {
                if (const auto it = docs_map.find(encoded_pk);
                    it != docs_map.end() && it->second != nullptr) {
                    const auto v = it->second->get<std::vector<float>>(kVecField);
                    if (v.has_value() && static_cast<int>(v->size()) == dim_) {
                        prev_scoped_vec = *v;
                    }
                }
            }
            if (has_legacy_alias) {
                if (const auto it = docs_map.find(std::string(stmt_id));
                    it != docs_map.end() && it->second != nullptr) {
                    const auto bare_tenant = it->second->get<std::string>("tenant_id");
                    if (bare_tenant.has_value() && *bare_tenant != tenant_id) {
                        bare_belongs_to_other_tenant = true;
                    } else {
                        bare_may_exist = true;
                        const auto v = it->second->get<std::vector<float>>(kVecField);
                        if (v.has_value() && static_cast<int>(v->size()) == dim_) {
                            prev_bare_vec = *v;
                        }
                    }
                }
            }
        } else if (fetch.error().code() == zvec::StatusCode::NOT_FOUND) {
            // Absent; nothing to preserve or delete.
        } else if (fetch.error().code() == zvec::StatusCode::NOT_SUPPORTED) {
            bare_may_exist = has_legacy_alias;
            if (!has_quarantined_prior && has_zvec_table) {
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
                            prev_scoped_vec = old_vec;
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

    auto make_doc = [&](std::string pk_val, const std::vector<float>& v) {
        return make_zvec_doc(std::move(pk_val), tenant_id, stmt_id, v, has_stmt_id_field_);
    };

    auto upsert_scoped = [&]() {
        std::vector<zvec::Doc> docs{make_doc(encoded_pk, vec)};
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

    auto restore_or_quarantine_encoded =
        [&](bool allow_bare_fallback,
            const std::optional<std::vector<float>>& target_prior) -> std::optional<std::string> {
        std::string rollback_detail;
        bool restored = false;
        if (target_prior.has_value()) {
            std::vector<zvec::Doc> restore_docs{make_doc(encoded_pk, *target_prior)};
            auto res = coll_->Upsert(restore_docs);
            restored = res.has_value() && !res.value().empty() && res.value()[0].ok();
            if (!restored) {
                rollback_detail = !res.has_value()
                    ? ("restore prior vector: " + res.error().message())
                    : (res.value().empty()
                           ? "restore prior vector: empty write results"
                           : ("restore prior vector: " + res.value()[0].message()));
            }
        } else {
            auto undo = coll_->Delete(std::vector<std::string>{encoded_pk});
            restored = undo.has_value() && !undo.value().empty() &&
                       (undo.value()[0].ok() ||
                        undo.value()[0].code() == zvec::StatusCode::NOT_FOUND);
            if (!restored) {
                rollback_detail = !undo.has_value()
                    ? ("undo delete: " + undo.error().message())
                    : (undo.value().empty()
                           ? "undo delete: empty write results"
                           : ("undo delete: " + undo.value()[0].message()));
                if (allow_bare_fallback && prev_bare_vec.has_value()) {
                    std::vector<zvec::Doc> restore_bare{make_doc(encoded_pk, *prev_bare_vec)};
                    auto res = coll_->Upsert(restore_bare);
                    restored = res.has_value() && !res.value().empty() && res.value()[0].ok();
                    if (!restored) {
                        rollback_detail += "; restore bare vector: ";
                        if (!res.has_value()) {
                            rollback_detail += res.error().message();
                        } else if (res.value().empty()) {
                            rollback_detail += "empty write results";
                        } else {
                            rollback_detail += res.value()[0].message();
                        }
                    }
                }
            }
        }
        if (restored) {
            if (!has_quarantined_prior) {
                std::lock_guard<std::mutex> state_lock(state_mu_);
                quarantined_pks_.erase(encoded_pk);
            }
            return std::nullopt;
        }
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            quarantined_pks_[encoded_pk] = target_prior;
        }
        return rollback_detail;
    };

    // Always Upsert encoded_pk FIRST and Delete bare legacy alias SECOND:
    // if Upsert fails, bare_pk is untouched; if Delete fails, restore encoded_pk
    // to its prior state or quarantine it so stale writes never leak into queries.
    upsert_scoped();

    bool deleted_bare_alias = false;
    if (has_legacy_alias && bare_may_exist && !bare_belongs_to_other_tenant) {
        if (const auto cleanup_err = delete_legacy_alias(); cleanup_err.has_value()) {
            const auto rb_err = restore_or_quarantine_encoded(
                /*allow_bare_fallback=*/true, prev_scoped_vec);
            if (rb_err.has_value()) {
                throw std::runtime_error(
                    "ZvecVectorIndex::insert legacy-key cleanup: " + *cleanup_err +
                    " (rollback failed: " + *rb_err + ")");
            }
            throw std::runtime_error(
                "ZvecVectorIndex::insert legacy-key cleanup: " + *cleanup_err);
        }
        deleted_bare_alias = true;
    }

    if (tx_guard.has_value()) {
        try {
            tx_guard->commit();
        } catch (...) {
            bool restored_bare = false;
            if (deleted_bare_alias && prev_bare_vec.has_value() && !prev_scoped_vec.has_value()) {
                std::vector<zvec::Doc> bdocs{make_doc(std::string(stmt_id), *prev_bare_vec)};
                auto br = coll_->Upsert(bdocs);
                restored_bare = br.has_value() && !br.value().empty() && br.value()[0].ok();
                if (restored_bare) {
                    (void)restore_or_quarantine_encoded(/*allow_bare_fallback=*/false, std::nullopt);
                }
            }
            if (!restored_bare) {
                const auto fallback_target =
                    (deleted_bare_alias && prev_bare_vec.has_value() && !prev_scoped_vec.has_value())
                        ? prev_bare_vec
                        : prev_scoped_vec;
                (void)restore_or_quarantine_encoded(/*allow_bare_fallback=*/false, fallback_target);
            }
            throw;
        }
    }

    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        quarantined_pks_.erase(encoded_pk);
        if (in_outer_tx) {
            outer_tx_touched_[std::string(tenant_id)].insert(std::string(stmt_id));
            outer_tx_undos_[conn.raw()].push_back(OuterTxUndoEntry{
                std::string(tenant_id),
                std::string(stmt_id),
                encoded_pk,
                std::move(prev_scoped_vec),
                deleted_bare_alias,
                std::move(prev_bare_vec),
            });
        } else {
            if (auto tit = outer_tx_touched_.find(std::string(tenant_id));
                tit != outer_tx_touched_.end()) {
                tit->second.erase(std::string(stmt_id));
                if (tit->second.empty()) {
                    outer_tx_touched_.erase(tit);
                }
            }
        }
    }
    }
    if (in_outer_tx) {
        TxHookRegistry::instance().attach(conn.raw(), this);
    }
}

std::vector<ScoredId> ZvecVectorIndex::search_topk(persistence::Connection& conn,
                                                   const std::vector<float>& query,
                                                   int k, const SearchScope& scope) {
    if (k <= 0) return {};

    // ① tenant allowlist 防 filter 注入(跨租户绕过)。
    validate_tenant_filter_id(scope.tenant_id);

    std::unordered_map<std::string, std::optional<std::vector<float>>> quarantined;
    std::unordered_set<std::string> touched_sids;
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        quarantined = quarantined_pks_;
        if (const auto tit = outer_tx_touched_.find(scope.tenant_id);
            tit != outer_tx_touched_.end()) {
            touched_sids = tit->second;
        }
    }

    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    const bool has_deleted_col =
        has_zvec_table && persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");

    std::optional<std::unordered_map<std::string, std::string>> hash_to_stmt_id;
    auto resolve_doc_stmt_id = [&](const zvec::Doc& doc) -> std::optional<std::string> {
        const std::string pk = doc.pk();
        std::string stored_sid = doc.get<std::string>(kStmtIdField).value_or("");
        if (stored_sid.empty() && pk.starts_with(detail::kZvecPkHashPrefix) && has_zvec_table) {
            if (!hash_to_stmt_id.has_value()) {
                hash_to_stmt_id.emplace();
                sqlite3_stmt* hraw = nullptr;
                if (sqlite3_prepare_v2(conn.raw(),
                                       "SELECT stmt_id FROM zvec_vectors WHERE tenant_id = ?1",
                                       -1, &hraw, nullptr) == SQLITE_OK) {
                    StmtHandle hh(hraw);
                    bind_sv(hh.get(), 1, scope.tenant_id);
                    while (sqlite3_step(hh.get()) == SQLITE_ROW) {
                        std::string sid = column_text_exact(hh.get(), 0);
                        if (!sid.empty()) {
                            (*hash_to_stmt_id)[detail::encode_zvec_primary_key(scope.tenant_id, sid)] =
                                std::move(sid);
                        }
                    }
                }
            }
            if (const auto hit = hash_to_stmt_id->find(pk); hit != hash_to_stmt_id->end()) {
                stored_sid = hit->second;
            }
        }
        return detail::decode_zvec_statement_id(pk, scope.tenant_id, stored_sid);
    };

    const std::string filter = "tenant_id = '" + scope.tenant_id + "'";
    const std::string q_bytes(reinterpret_cast<const char*>(query.data()),
                              query.size() * sizeof(float));

    // P2 #7 + P2 #6: 当被排除的候选占满初始 over-fetch 窗口时,加倍 fetch_k 重试,
    // 若到达 max_fetch_k_ 上限仍未凑足 k 个或检测到 SQLite/zvec 漂移,则退回 authoritative zvec_vectors 合格全集完成精排。
    const int cap = std::clamp(max_fetch_k_, 1, kZvecMaxTopK);
    const std::int64_t desired_fetch =
        std::max<std::int64_t>(static_cast<std::int64_t>(k) * kOverFetch, 16);
    int fetch_k = static_cast<int>(
        std::min(static_cast<std::int64_t>(cap), desired_fetch));
    constexpr std::size_t kSqlBatch = 500;

    std::vector<ScoredId> out;
    bool hit_fetch_cap = false;
    bool force_exact_scan = false;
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
        if (docs.empty()) {
            if (has_zvec_table &&
                (!touched_sids.empty() ||
                 has_any_live_zvec_vectors(conn.raw(), scope.tenant_id, has_deleted_col))) {
                force_exact_scan = true;
                break;
            }
            return {};
        }

        struct CandItem {
            std::string stmt_id;
            double score;
            bool is_scoped;
        };
        std::vector<CandItem> cand;
        cand.reserve(docs.size());
        bool adjusted_scores = false;
        for (const auto& d : docs) {
            const std::string pk = d->pk();
            auto stmt_id = resolve_doc_stmt_id(*d);
            if (!stmt_id || stmt_id->empty()) continue;
            const bool is_scoped =
                (pk == detail::encode_zvec_primary_key(scope.tenant_id, *stmt_id));
            double score = 1.0 - static_cast<double>(d->score());
            if (const auto qit = quarantined.find(pk); qit != quarantined.end()) {
                if (!qit->second.has_value()) {
                    continue;
                }
                score = cosine(query, *qit->second);
                adjusted_scores = true;
            }
            cand.push_back({std::move(*stmt_id), score, is_scoped});
        }
        if (cand.empty() && touched_sids.empty()) {
            if (static_cast<int>(docs.size()) < fetch_k) {
                if (has_zvec_table &&
                    has_any_live_zvec_vectors(conn.raw(), scope.tenant_id, has_deleted_col)) {
                    force_exact_scan = true;
                    break;
                }
                return {};
            }
            if (fetch_k >= cap) {
                hit_fetch_cap = true;
                break;
            }
            fetch_k = (fetch_k > cap / 2) ? cap : (fetch_k * 2);
            continue;
        }

        std::vector<std::string> scope_check_ids;
        scope_check_ids.reserve(cand.size() + touched_sids.size());
        std::unordered_set<std::string> scope_check_seen;
        for (const auto& c : cand) {
            if (scope_check_seen.insert(c.stmt_id).second) {
                scope_check_ids.push_back(c.stmt_id);
            }
        }
        for (const auto& tsid : touched_sids) {
            if (scope_check_seen.insert(tsid).second) {
                scope_check_ids.push_back(tsid);
            }
        }

        // ② SQL 精过滤 scope, 逐字对齐 SqliteBlobVectorIndex。分批防超 SQLite 参数上限。
        const auto passed = filter_statement_ids_by_scope(
            conn.raw(), scope, scope_check_ids, kSqlBatch, "ZvecVectorIndex::search_topk prepare");

        std::unordered_map<std::string, double> zv_scores;
        bool detected_drift = false;
        if (has_zvec_table && !passed.empty()) {
            std::vector<std::string> passed_list(passed.begin(), passed.end());
            zv_scores = fetch_zvec_vectors_scores(
                conn.raw(), scope.tenant_id, has_deleted_col, passed_list, query, kSqlBatch,
                "ZvecVectorIndex::search_topk rescore prepare");
        }

        std::unordered_map<std::string, double> best_by_id;
        best_by_id.reserve(passed.size());
        std::vector<std::string> order;
        order.reserve(passed.size());
        for (const auto& c : cand) {
            if (!passed.contains(c.stmt_id)) continue;
            double eff_score = c.score;
            if (has_zvec_table && (c.is_scoped || touched_sids.contains(c.stmt_id))) {
                if (const auto zit = zv_scores.find(c.stmt_id); zit != zv_scores.end()) {
                    if (std::abs(zit->second - c.score) > kDriftTolerance) {
                        detected_drift = true;
                    }
                    eff_score = zit->second;
                    adjusted_scores = true;
                } else if (touched_sids.contains(c.stmt_id)) {
                    // Inserted inside an outer SQLite tx that rolled back: absent from zvec_vectors.
                    continue;
                }
            }
            auto [it, inserted] = best_by_id.emplace(c.stmt_id, eff_score);
            if (inserted) {
                order.push_back(c.stmt_id);
            } else if (eff_score > it->second) {
                it->second = eff_score;
                adjusted_scores = true;
            }
        }
        if (has_zvec_table) {
            for (const auto& tsid : touched_sids) {
                if (!passed.contains(tsid)) continue;
                const auto zit = zv_scores.find(tsid);
                if (zit == zv_scores.end()) continue;
                auto [it, inserted] = best_by_id.emplace(tsid, zit->second);
                if (inserted) {
                    order.push_back(tsid);
                    adjusted_scores = true;
                } else if (zit->second > it->second) {
                    it->second = zit->second;
                    adjusted_scores = true;
                }
            }
        }

        out.clear();
        out.reserve(order.size());
        for (const auto& sid : order) {
            out.push_back({sid, best_by_id[sid]});
        }
        if (adjusted_scores) {
            std::sort(out.begin(), out.end(),
                      [](const ScoredId& a, const ScoredId& b) { return a.score > b.score; });
        }
        if (static_cast<int>(out.size()) > k) {
            out.resize(static_cast<std::size_t>(k));
        }

        if (detected_drift) {
            force_exact_scan = true;
            break;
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
    if ((hit_fetch_cap && static_cast<int>(out.size()) < k) || force_exact_scan) {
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
            const bool has_sv_table =
                persistence::detail::table_exists(conn.raw(), "statement_vectors");
            const std::string scope_where = search_scope_sql_where("s");
            const std::string deleted_pred =
                has_deleted_col ? " AND COALESCE(zv.deleted, 0) = 0" : "";
            std::string exact_sql =
                "SELECT zv.stmt_id, zv.vector_blob "
                "FROM zvec_vectors zv "
                "JOIN statements s ON s.id = zv.stmt_id AND s.tenant_id = zv.tenant_id "
                "WHERE zv.tenant_id = :scope_tenant" +
                deleted_pred + scope_where;
            if (has_sv_table) {
                exact_sql +=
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
            }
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
        } else if (persistence::detail::table_exists(conn.raw(), "statement_vectors")) {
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
        // tombstones, quarantined rollbacks, and rolled-back outer-tx inserts stay suppressed).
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
                const std::string pk = d->pk();
                auto stmt_id = resolve_doc_stmt_id(*d);
                if (!stmt_id || stmt_id->empty()) continue;
                if (zv_all_ids.contains(*stmt_id) || sv_all_ids.contains(*stmt_id) ||
                    exact_ids.contains(*stmt_id) ||
                    (has_zvec_table && touched_sids.contains(*stmt_id))) {
                    continue;
                }
                double score = 1.0 - static_cast<double>(d->score());
                if (const auto qit = quarantined.find(pk); qit != quarantined.end()) {
                    if (!qit->second.has_value()) {
                        continue;
                    }
                    score = cosine(query, *qit->second);
                }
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
            std::vector<std::string> ext_id_list;
            ext_id_list.reserve(ext_candidates.size());
            for (const auto& [sid, sc] : ext_candidates) {
                (void)sc;
                ext_id_list.push_back(sid);
            }
            const auto ext_passed = filter_statement_ids_by_scope(
                conn.raw(), scope, ext_id_list, kSqlBatch,
                "ZvecVectorIndex::search_topk external filter");
            for (const auto& sid : ext_id_list) {
                if (ext_passed.contains(sid) && exact_ids.insert(sid).second) {
                    exact.push_back({sid, ext_candidates[sid]});
                }
            }
        }
        std::sort(exact.begin(), exact.end(),
                  [](const ScoredId& a, const ScoredId& b) { return a.score > b.score; });
        if (static_cast<int>(exact.size()) > k) {
            exact.resize(static_cast<std::size_t>(k));
        }
        if (!exact.empty() || force_exact_scan) {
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
    std::vector<std::string> cleared_pks;
    std::vector<std::string> cleared_sids;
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
        std::vector<std::optional<std::string>> sids;
        pks.reserve(docs.size());
        sids.reserve(docs.size());
        for (const auto& d : docs) {
            std::string pk(d->pk());
            const std::string stored_sid = d->get<std::string>(kStmtIdField).value_or("");
            const auto sid = detail::decode_zvec_statement_id(pk, tenant_id, stored_sid);
            if (skip_stmt_ids != nullptr && !skip_stmt_ids->empty()) {
                if (sid.has_value() && skip_stmt_ids->contains(*sid)) {
                    continue;
                }
            }
            if (!failed_keys.contains(pk) && attempted_pks.insert(pk).second) {
                pks.push_back(std::move(pk));
                sids.push_back(sid);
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
                    cleared_pks.push_back(pks[i]);
                    if (sids[i].has_value()) cleared_sids.push_back(*sids[i]);
                } else if (statuses[i].code() == zvec::StatusCode::NOT_FOUND) {
                    cleared_pks.push_back(pks[i]);
                    if (sids[i].has_value()) cleared_sids.push_back(*sids[i]);
                } else {
                    failed_keys.insert(pks[i]);
                }
            } else {
                failed_keys.insert(pks[i]);
            }
        }
    }
    if (!cleared_pks.empty() || (skip_stmt_ids == nullptr && failed_keys.empty())) {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        for (const auto& pk : cleared_pks) {
            quarantined_pks_.erase(pk);
        }
        if (skip_stmt_ids == nullptr && failed_keys.empty()) {
            outer_tx_touched_.erase(std::string(tenant_id));
        } else if (auto tit = outer_tx_touched_.find(std::string(tenant_id));
                   tit != outer_tx_touched_.end()) {
            for (const auto& sid : cleared_sids) {
                tit->second.erase(sid);
            }
            if (tit->second.empty()) {
                outer_tx_touched_.erase(tit);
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
    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    const bool has_deleted_col =
        has_zvec_table && persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");
    const bool in_outer_tx = has_zvec_table && (sqlite3_get_autocommit(conn.raw()) == 0);

    // Uniform lock order everywhere: SQLite write lock FIRST, write_mu_ SECOND.
    std::optional<persistence::TransactionGuard> tx_guard;
    if (has_zvec_table) {
        tx_guard.emplace(conn);
    }
    std::optional<std::string> first_err;
    {
    std::lock_guard<std::mutex> write_lock(write_mu_);

    const std::string encoded_pk = detail::encode_zvec_primary_key(tenant_id, stmt_id);
    const bool has_legacy_alias =
        (std::string_view(encoded_pk) != stmt_id) && detail::is_valid_zvec_pk(stmt_id);
    std::optional<std::vector<float>> prev_scoped_vec;
    std::optional<std::vector<float>> prev_bare_vec;
    if (in_outer_tx) {
        std::vector<std::string> fetch_pks{encoded_pk};
        if (has_legacy_alias) fetch_pks.emplace_back(stmt_id);
        auto fetch = coll_->Fetch(fetch_pks, std::nullopt, /*include_vector=*/true);
        if (fetch.has_value()) {
            const auto& docs_map = fetch.value();
            if (const auto it = docs_map.find(encoded_pk);
                it != docs_map.end() && it->second != nullptr) {
                const auto v = it->second->get<std::vector<float>>(kVecField);
                if (v.has_value() && static_cast<int>(v->size()) == dim_) {
                    prev_scoped_vec = *v;
                }
            }
            if (has_legacy_alias) {
                if (const auto it = docs_map.find(std::string(stmt_id));
                    it != docs_map.end() && it->second != nullptr) {
                    const auto bare_tenant = it->second->get<std::string>("tenant_id");
                    if (!bare_tenant.has_value() || *bare_tenant == tenant_id) {
                        const auto v = it->second->get<std::vector<float>>(kVecField);
                        if (v.has_value() && static_cast<int>(v->size()) == dim_) {
                            prev_bare_vec = *v;
                        }
                    }
                }
            }
        }
    }

    if (has_zvec_table) {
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

    // Delete the tenant-scoped key, plus the pre-v1 bare alias only when stmt_id
    // is a distinct, valid zvec PK (avoids INVALID_ARGUMENT on non-PK chars / >64 chars).
    std::vector<std::string> pks{encoded_pk};
    if (has_legacy_alias) {
        pks.emplace_back(stmt_id);
    }
    auto r = coll_->Delete(pks);
    if (tx_guard.has_value()) {
        try {
            tx_guard->commit();
        } catch (...) {
            if (has_zvec_table) {
                std::lock_guard<std::mutex> state_lock(state_mu_);
                outer_tx_touched_[std::string(tenant_id)].insert(std::string(stmt_id));
            }
            throw;
        }
    }
    if (!r.has_value())
        throw std::runtime_error("ZvecVectorIndex::remove: " + r.error().message());
    const auto& statuses = r.value();
    std::vector<std::string> deleted_pks;
    for (std::size_t i = 0; i < pks.size(); ++i) {
        if (i >= statuses.size()) {
            if (!first_err.has_value()) {
                first_err = "ZvecVectorIndex::remove: incomplete delete status list";
            }
            continue;
        }
        if (statuses[i].ok() || statuses[i].code() == zvec::StatusCode::NOT_FOUND) {
            deleted_pks.push_back(pks[i]);
        } else if (!first_err.has_value()) {
            first_err = "ZvecVectorIndex::remove (" + pks[i] + "): " + statuses[i].message();
        }
    }
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        for (const auto& pk : deleted_pks) {
            quarantined_pks_.erase(pk);
        }
        if (in_outer_tx) {
            outer_tx_touched_[std::string(tenant_id)].insert(std::string(stmt_id));
            outer_tx_undos_[conn.raw()].push_back(OuterTxUndoEntry{
                std::string(tenant_id),
                std::string(stmt_id),
                encoded_pk,
                std::move(prev_scoped_vec),
                prev_bare_vec.has_value(),
                std::move(prev_bare_vec),
            });
        } else {
            if (auto tit = outer_tx_touched_.find(std::string(tenant_id));
                tit != outer_tx_touched_.end()) {
                tit->second.erase(std::string(stmt_id));
                if (tit->second.empty()) {
                    outer_tx_touched_.erase(tit);
                }
            }
        }
    }
    }
    if (in_outer_tx) {
        TxHookRegistry::instance().attach(conn.raw(), this);
    }
    if (first_err.has_value()) {
        throw std::runtime_error(*first_err);
    }
}

}  // namespace starling::vector
