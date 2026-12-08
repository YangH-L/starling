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
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unistd.h>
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
constexpr const char* kPendingSyncFile = ".starling_pending_sync";
// KNN over-fetch 倍数:zvec 多取候选,SQL scope 精过滤后取 k(候选被 holder/state
// 精过滤掉时仍尽量凑足 k)。
constexpr int kOverFetch = 4;
// Pinned zvec v0.5.0 enforces a hard upper bound of 100,000 on SearchQuery::topk_.
constexpr int kZvecMaxTopK = 100000;
constexpr double kDriftTolerance = 1e-4;

enum class SqliteMirrorKind { kAbsent, kLive, kTombstoned };

struct SqliteMirrorRow {
    SqliteMirrorKind kind = SqliteMirrorKind::kAbsent;
    std::int64_t rowid = 0;
    int deleted = 0;
    std::vector<float> vec;
};

struct ZvecMirrorScoreMeta {
    double score = 0.0;
    std::int64_t rowid = 0;
    int deleted = 0;
};

std::string hex_encode(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2U);
    for (const char ch : bytes) {
        const auto b = static_cast<unsigned char>(ch);
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

std::optional<std::string> hex_decode(std::string_view hex) {
    if ((hex.size() % 2U) != 0U) return std::nullopt;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.reserve(hex.size() / 2U);
    for (std::size_t i = 0; i < hex.size(); i += 2U) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1U]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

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

std::unordered_map<std::string, ZvecMirrorScoreMeta> fetch_zvec_vectors_scores(
        sqlite3* db,
        std::string_view tenant_id,
        bool has_deleted_col,
        const std::vector<std::string>& stmt_ids,
        const std::vector<float>& query,
        std::size_t batch_size,
        const char* err_ctx) {
    std::unordered_map<std::string, ZvecMirrorScoreMeta> scores;
    if (stmt_ids.empty()) return scores;
    const std::string deleted_pred =
        has_deleted_col ? " AND COALESCE(deleted, 0) = 0" : "";
    for (std::size_t off = 0; off < stmt_ids.size(); off += batch_size) {
        const std::size_t end = std::min(stmt_ids.size(), off + batch_size);
        const std::size_t count = end - off;
        std::string sql =
            "SELECT stmt_id, vector_blob, _rowid_ FROM zvec_vectors "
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
            const std::int64_t rid = sqlite3_column_int64(h.get(), 2);
            if (sid.empty() || bp == nullptr || bb <= 0) continue;
            std::string blob(static_cast<const char*>(bp), static_cast<std::size_t>(bb));
            scores[std::move(sid)] = ZvecMirrorScoreMeta{
                cosine(query, from_blob(blob)),
                rid,
                0,
            };
        }
    }
    return scores;
}

SqliteMirrorRow fetch_single_sqlite_mirror_row(
        sqlite3* db,
        std::string_view tenant_id,
        std::string_view stmt_id,
        bool has_deleted_col,
        int expected_dim,
        const char* err_ctx) {
    SqliteMirrorRow out;
    const char* prior_sql = has_deleted_col
        ? "SELECT _rowid_, vector_blob, COALESCE(deleted, 0) FROM zvec_vectors "
          "WHERE tenant_id=?1 AND stmt_id=?2 LIMIT 1"
        : "SELECT _rowid_, vector_blob, 0 FROM zvec_vectors "
          "WHERE tenant_id=?1 AND stmt_id=?2 LIMIT 1";
    sqlite3_stmt* prow = nullptr;
    if (sqlite3_prepare_v2(db, prior_sql, -1, &prow, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, err_ctx);
    StmtHandle ph(prow);
    bind_sv(ph.get(), 1, tenant_id);
    bind_sv(ph.get(), 2, stmt_id);
    if (sqlite3_step(ph.get()) == SQLITE_ROW) {
        out.rowid = sqlite3_column_int64(ph.get(), 0);
        const int deleted_flag = sqlite3_column_int(ph.get(), 2);
        out.deleted = deleted_flag;
        if (deleted_flag != 0) {
            out.kind = SqliteMirrorKind::kTombstoned;
            return out;
        }
        const void* bp = sqlite3_column_blob(ph.get(), 1);
        const int bb = sqlite3_column_bytes(ph.get(), 1);
        if (bp != nullptr && bb > 0) {
            std::string blob(static_cast<const char*>(bp), static_cast<std::size_t>(bb));
            std::vector<float> old_vec = from_blob(blob);
            if (static_cast<int>(old_vec.size()) == expected_dim) {
                out.kind = SqliteMirrorKind::kLive;
                out.vec = std::move(old_vec);
            }
        }
    }
    return out;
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

}  // namespace

ZvecVectorIndex::ZvecVectorIndex(const std::string& store_path, int dimension)
    : store_path_(store_path), dim_(dimension) {
    auto schema = make_schema(dimension);
    auto created =
        zvec::Collection::CreateAndOpen(store_path, schema, zvec::CollectionOptions{});
    if (created.has_value()) {
        coll_ = std::move(created).value();
        has_stmt_id_field_ = true;
    } else {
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
    std::lock_guard<std::mutex> state_lock(state_mu_);
    load_pending_sync_locked();
}

ZvecVectorIndex::~ZvecVectorIndex() {
    std::lock_guard<std::mutex> state_lock(state_mu_);
    if (sync_file_dirty_) {
        persist_pending_sync_locked();
    }
}

void ZvecVectorIndex::load_pending_sync_locked() {
    if (store_path_.empty()) return;
    try {
        const std::filesystem::path file_path =
            std::filesystem::path(store_path_) / kPendingSyncFile;
        if (!std::filesystem::exists(file_path)) return;
        std::ifstream in(file_path);
        if (!in.is_open()) return;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            std::istringstream iss(line);
            std::string tag;
            if (!(iss >> tag)) continue;
            if (tag == "Q2") {
                std::string pk_hex, tenant_hex, sid_hex;
                int has_vec = 0;
                if (!(iss >> pk_hex >> tenant_hex >> sid_hex >> has_vec)) continue;
                auto pk = hex_decode(pk_hex);
                auto tenant = hex_decode(tenant_hex);
                auto sid = hex_decode(sid_hex);
                if (!pk.has_value() || pk->empty() || !tenant.has_value() ||
                    !sid.has_value() || sid->empty()) {
                    continue;
                }
                QuarantinedEntry entry;
                entry.tenant_id = std::move(*tenant);
                entry.stmt_id = std::move(*sid);
                if (has_vec == 1) {
                    std::string blob_hex;
                    if (!(iss >> blob_hex)) continue;
                    auto blob = hex_decode(blob_hex);
                    if (!blob.has_value()) continue;
                    std::vector<float> vec = from_blob(*blob);
                    if (static_cast<int>(vec.size()) != dim_) continue;
                    entry.prior_vec = std::move(vec);
                }
                quarantined_pks_[std::move(*pk)] = std::move(entry);
            } else if (tag == "Q") {
                std::string pk_hex;
                int has_vec = 0;
                if (!(iss >> pk_hex >> has_vec)) continue;
                auto pk = hex_decode(pk_hex);
                if (!pk.has_value() || pk->empty()) continue;
                QuarantinedEntry entry;
                if (has_vec == 1) {
                    std::string blob_hex;
                    if (!(iss >> blob_hex)) continue;
                    auto blob = hex_decode(blob_hex);
                    if (!blob.has_value()) continue;
                    std::vector<float> vec = from_blob(*blob);
                    if (static_cast<int>(vec.size()) != dim_) continue;
                    entry.prior_vec = std::move(vec);
                }
                quarantined_pks_[std::move(*pk)] = std::move(entry);
            } else if (tag == "O3") {
                std::string tenant_hex;
                std::string sid_hex;
                int is_rm = 0;
                int clean_bare = 1;
                int has_pre = 0;
                std::int64_t pre_rowid = 0;
                int pre_deleted = 0;
                if (!(iss >> tenant_hex >> sid_hex >> is_rm >> clean_bare >>
                      has_pre >> pre_rowid >> pre_deleted)) {
                    continue;
                }
                auto tenant = hex_decode(tenant_hex);
                auto sid = hex_decode(sid_hex);
                if (!tenant.has_value() || !sid.has_value() || sid->empty()) continue;
                pending_outer_tx_[*tenant][*sid] = PendingSyncEntry{
                    nullptr,
                    ++sync_generation_,
                    is_rm != 0,
                    clean_bare != 0,
                    has_pre != 0,
                    pre_rowid,
                    pre_deleted,
                };
            } else if (tag == "O" || tag == "O2") {
                std::string tenant_hex;
                std::string sid_hex;
                int is_rm = 0;
                if (!(iss >> tenant_hex >> sid_hex)) continue;
                if (tag == "O2") {
                    (void)(iss >> is_rm);
                }
                auto tenant = hex_decode(tenant_hex);
                auto sid = hex_decode(sid_hex);
                if (!tenant.has_value() || !sid.has_value() || sid->empty()) continue;
                pending_outer_tx_[*tenant][*sid] = PendingSyncEntry{
                    nullptr,
                    ++sync_generation_,
                    is_rm != 0,
                    /*clean_bare=*/true,
                    /*has_pre_state=*/false,
                    /*pre_rowid=*/0,
                    /*pre_deleted=*/0,
                };
            }
        }
    } catch (...) {
    }
}

void ZvecVectorIndex::persist_pending_sync_locked() {
    if (store_path_.empty()) {
        sync_file_dirty_ = false;
        return;
    }
    try {
        const std::filesystem::path dir_path(store_path_);
        const std::filesystem::path file_path = dir_path / kPendingSyncFile;
        if (quarantined_pks_.empty() && pending_outer_tx_.empty()) {
            std::error_code ec;
            std::filesystem::remove(file_path, ec);
            sync_file_dirty_ = std::filesystem::exists(file_path, ec);
            return;
        }
        std::error_code dir_ec;
        if (!std::filesystem::exists(dir_path, dir_ec)) {
            sync_file_dirty_ = true;
            return;
        }

        std::ostringstream payload;
        for (const auto& [pk, entry] : quarantined_pks_) {
            payload << "Q2 " << hex_encode(pk) << ' ' << hex_encode(entry.tenant_id) << ' '
                    << hex_encode(entry.stmt_id) << ' ';
            if (entry.prior_vec.has_value()) {
                payload << "1 " << hex_encode(to_blob(*entry.prior_vec)) << '\n';
            } else {
                payload << "0\n";
            }
        }
        for (const auto& [tenant, entries] : pending_outer_tx_) {
            for (const auto& [sid, entry] : entries) {
                payload << "O3 " << hex_encode(tenant) << ' ' << hex_encode(sid) << ' '
                        << (entry.is_remove ? 1 : 0) << ' '
                        << (entry.clean_bare ? 1 : 0) << ' '
                        << (entry.has_pre_state ? 1 : 0) << ' '
                        << entry.pre_rowid << ' '
                        << entry.pre_deleted << '\n';
            }
        }
        const std::string data = payload.str();

        // Try unique non-colliding temporary filenames first for atomic rename,
        // avoiding collisions with pre-existing directories or concurrent writers.
        const std::string pid_str = std::to_string(::getpid());
        for (int attempt = 0; attempt < 16; ++attempt) {
            const std::uint64_t seq = ++tmp_file_seq_;
            const std::filesystem::path tmp_path =
                dir_path / (std::string(kPendingSyncFile) + ".tmp." + pid_str + "." +
                            std::to_string(seq));
            std::error_code ex_ec;
            if (std::filesystem::exists(tmp_path, ex_ec)) {
                continue;
            }
            std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                continue;
            }
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
            out.flush();
            if (!out.good()) {
                out.close();
                std::error_code rm_ec;
                std::filesystem::remove(tmp_path, rm_ec);
                continue;
            }
            out.close();
            std::error_code ren_ec;
            std::filesystem::rename(tmp_path, file_path, ren_ec);
            if (!ren_ec) {
                sync_file_dirty_ = false;
                return;
            }
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
        }

        // Direct fallback if temp file creation or rename failed.
        std::ofstream direct(file_path, std::ios::binary | std::ios::trunc);
        if (direct.is_open()) {
            direct.write(data.data(), static_cast<std::streamsize>(data.size()));
            direct.flush();
            if (direct.good()) {
                sync_file_dirty_ = false;
                return;
            }
        }
        sync_file_dirty_ = true;
    } catch (...) {
        sync_file_dirty_ = true;
    }
}

void ZvecVectorIndex::reconcile_pending_outer_tx(persistence::Connection& conn,
                                                 std::string_view tenant_id) {
    if (sqlite3_get_autocommit(conn.raw()) == 0) {
        return;
    }
    struct CandSync {
        std::string sid;
        PendingSyncEntry entry;
    };
    std::vector<CandSync> candidates;
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        const auto tit = pending_outer_tx_.find(std::string(tenant_id));
        if (tit == pending_outer_tx_.end() || tit->second.empty()) {
            return;
        }
        candidates.reserve(tit->second.size());
        for (const auto& [sid, entry] : tit->second) {
            candidates.push_back({sid, entry});
        }
    }
    if (candidates.empty()) return;

    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    if (!has_zvec_table) return;
    const bool has_deleted_col =
        persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");

    // Read committed SQLite state BEFORE acquiring write_mu_ to maintain strict lock hierarchy.
    std::unordered_map<std::string, SqliteMirrorRow> mirror_rows;
    for (const auto& cand : candidates) {
        mirror_rows.emplace(
            cand.sid,
            fetch_single_sqlite_mirror_row(
                conn.raw(), tenant_id, cand.sid, has_deleted_col, dim_,
                "ZvecVectorIndex::reconcile_pending_outer_tx select"));
    }

    std::lock_guard<std::mutex> write_lock(write_mu_);
    bool mutated_state = false;
    for (const auto& cand : candidates) {
        const std::string& sid = cand.sid;
        const PendingSyncEntry& entry = cand.entry;
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            const auto tit = pending_outer_tx_.find(std::string(tenant_id));
            if (tit == pending_outer_tx_.end()) continue;
            const auto sit = tit->second.find(sid);
            if (sit == tit->second.end() || sit->second.generation != entry.generation) continue;
        }
        const std::string encoded_pk = detail::encode_zvec_primary_key(tenant_id, sid);
        const bool can_have_bare =
            (std::string_view(encoded_pk) != sid) &&
            detail::is_valid_zvec_pk(sid) &&
            !detail::is_encoded_zvec_pk(sid);
        const auto& mrow = mirror_rows[sid];
        const bool is_origin_or_detached =
            (entry.origin_db == nullptr || entry.origin_db == conn.raw());
        const bool changed_from_pre =
            !entry.has_pre_state ||
            (mrow.rowid != entry.pre_rowid) ||
            (mrow.deleted != entry.pre_deleted);

        bool synced = false;
        bool erase_scoped_quarantine = false;
        bool erase_bare_quarantine = false;

        if (!entry.clean_bare) {
            // Scoped-only recovery after rejected SQLite commit on remove():
            // re-upsert encoded_pk from live SQLite mirror without touching any
            // committed bare vector or bare quarantine entry.
            if (mrow.kind == SqliteMirrorKind::kLive) {
                std::vector<zvec::Doc> docs{make_zvec_doc(
                    encoded_pk, tenant_id, sid, mrow.vec, has_stmt_id_field_)};
                auto r = coll_->Upsert(docs);
                synced = r.has_value() && !r.value().empty() && r.value()[0].ok();
                erase_scoped_quarantine = synced;
            } else {
                synced = true;
            }
        } else if (!changed_from_pre) {
            // SQLite still matches the pre-transaction state for this connection.
            // If this is the originating connection (now in autocommit) or detached
            // (after reopen), the outer transaction rolled back: leave existing
            // external vectors (including bare aliases) untouched and clear pending.
            // If another connection is observing, origin_db's tx may still be open.
            if (is_origin_or_detached) {
                synced = true;
            }
        } else if (mrow.kind == SqliteMirrorKind::kLive) {
            // Committed replacement/insert visible to any autocommit connection:
            // sync encoded_pk and delete any obsolete bare alias owned by this doc.
            std::vector<zvec::Doc> docs{make_zvec_doc(
                encoded_pk, tenant_id, sid, mrow.vec, has_stmt_id_field_)};
            auto r = coll_->Upsert(docs);
            const bool upsert_ok = r.has_value() && !r.value().empty() && r.value()[0].ok();
            bool bare_ok = true;
            if (upsert_ok && can_have_bare) {
                auto fetch = coll_->Fetch(std::vector<std::string>{sid}, std::nullopt, false);
                bool need_bare_delete = false;
                if (fetch.has_value()) {
                    const auto it = fetch.value().find(sid);
                    if (it != fetch.value().end() && it->second != nullptr) {
                        const auto bt = it->second->get<std::string>("tenant_id");
                        const auto bsid = it->second->get<std::string>(kStmtIdField);
                        const bool owned_by_other =
                            (bt.has_value() && *bt != tenant_id) ||
                            (bsid.has_value() && !bsid->empty() && *bsid != sid);
                        if (!owned_by_other) {
                            need_bare_delete = true;
                        }
                    }
                } else if (fetch.error().code() == zvec::StatusCode::NOT_SUPPORTED) {
                    need_bare_delete = true;
                } else if (fetch.error().code() != zvec::StatusCode::NOT_FOUND) {
                    bare_ok = false;
                }
                if (need_bare_delete) {
                    auto del = coll_->Delete(std::vector<std::string>{sid});
                    bare_ok = del.has_value() && !del.value().empty() &&
                              (del.value()[0].ok() ||
                               del.value()[0].code() == zvec::StatusCode::NOT_FOUND);
                }
            }
            synced = upsert_ok && bare_ok;
            erase_scoped_quarantine = synced;
            erase_bare_quarantine = synced;
        } else if (mrow.kind == SqliteMirrorKind::kTombstoned ||
                   (!has_deleted_col && entry.is_remove)) {
            std::vector<std::string> del_pks{encoded_pk};
            bool bare_fetch_ok = true;
            if (can_have_bare) {
                auto fetch = coll_->Fetch(std::vector<std::string>{sid}, std::nullopt, false);
                if (fetch.has_value()) {
                    const auto it = fetch.value().find(sid);
                    if (it != fetch.value().end() && it->second != nullptr) {
                        const auto bt = it->second->get<std::string>("tenant_id");
                        const auto bsid = it->second->get<std::string>(kStmtIdField);
                        const bool owned_by_other =
                            (bt.has_value() && *bt != tenant_id) ||
                            (bsid.has_value() && !bsid->empty() && *bsid != sid);
                        if (!owned_by_other) {
                            del_pks.push_back(sid);
                        }
                    }
                } else if (fetch.error().code() == zvec::StatusCode::NOT_SUPPORTED) {
                    del_pks.push_back(sid);
                } else if (fetch.error().code() != zvec::StatusCode::NOT_FOUND) {
                    bare_fetch_ok = false;
                }
            }
            if (bare_fetch_ok) {
                auto del = coll_->Delete(del_pks);
                if (del.has_value() && del.value().size() == del_pks.size()) {
                    synced = true;
                    for (const auto& st : del.value()) {
                        if (!st.ok() && st.code() != zvec::StatusCode::NOT_FOUND) {
                            synced = false;
                            break;
                        }
                    }
                }
            }
            erase_scoped_quarantine = synced;
            erase_bare_quarantine = synced;
        } else if (is_origin_or_detached) {
            synced = true;
        }

        if (synced) {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            if (erase_scoped_quarantine) {
                quarantined_pks_.erase(encoded_pk);
            }
            if (erase_bare_quarantine && can_have_bare) {
                if (const auto qit = quarantined_pks_.find(sid);
                    qit != quarantined_pks_.end() && qit->second.tenant_id == tenant_id) {
                    quarantined_pks_.erase(qit);
                }
            }
            if (auto tit = pending_outer_tx_.find(std::string(tenant_id));
                tit != pending_outer_tx_.end()) {
                if (auto sit = tit->second.find(sid);
                    sit != tit->second.end() && sit->second.generation == entry.generation) {
                    tit->second.erase(sit);
                    if (tit->second.empty()) {
                        pending_outer_tx_.erase(tit);
                    }
                }
            }
            mutated_state = true;
        }
    }
    if (mutated_state) {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        persist_pending_sync_locked();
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
        (std::string_view(encoded_pk) != stmt_id) &&
        detail::is_valid_zvec_pk(stmt_id) &&
        !detail::is_encoded_zvec_pk(stmt_id);

    // Uniform lock order everywhere: SQLite write lock FIRST, write_mu_ SECOND
    // (prevents AB-BA deadlock when callers invoke insert/remove inside an outer tx).
    std::optional<persistence::TransactionGuard> tx_guard;
    if (has_zvec_table) {
        tx_guard.emplace(conn);
    }
    std::lock_guard<std::mutex> write_lock(write_mu_);

    // Inside an outer SQLite transaction (which may ROLLBACK or ROLLBACK TO SAVEPOINT),
    // write ONLY to ACID SQLite zvec_vectors and defer external zvec sync until commit.
    // This never touches SQLite commit/rollback hooks and stays durable across restarts.
    if (in_outer_tx) {
        // Capture pre-transaction _rowid_ / deleted state if not already tracked,
        // and assign a strictly newer _rowid_ via INSERT OR REPLACE so savepoint
        // rollback restores the exact pre-tx _rowid_ while any committed write
        // changes _rowid_ visibly to every autocommit connection.
        bool has_existing_pre = false;
        std::int64_t pre_rowid = 0;
        int pre_deleted = 0;
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            if (const auto tit = pending_outer_tx_.find(std::string(tenant_id));
                tit != pending_outer_tx_.end()) {
                if (const auto sit = tit->second.find(std::string(stmt_id));
                    sit != tit->second.end() && sit->second.clean_bare &&
                    sit->second.has_pre_state) {
                    has_existing_pre = true;
                    pre_rowid = sit->second.pre_rowid;
                    pre_deleted = sit->second.pre_deleted;
                }
            }
        }
        if (!has_existing_pre) {
            const auto pre_row = fetch_single_sqlite_mirror_row(
                conn.raw(), tenant_id, stmt_id, has_deleted_col, dim_,
                "ZvecVectorIndex::insert pre-state select");
            pre_rowid = pre_row.rowid;
            pre_deleted = pre_row.deleted;
        }
        const char* sql = has_deleted_col
            ? "INSERT OR REPLACE INTO zvec_vectors(_rowid_, tenant_id, stmt_id, vector_blob, deleted) "
              "VALUES(MAX(COALESCE((SELECT MAX(_rowid_) FROM zvec_vectors), 0), ?4) + 1, "
              "?1, ?2, ?3, 0)"
            : "INSERT OR REPLACE INTO zvec_vectors(_rowid_, tenant_id, stmt_id, vector_blob) "
              "VALUES(MAX(COALESCE((SELECT MAX(_rowid_) FROM zvec_vectors), 0), ?4) + 1, "
              "?1, ?2, ?3)";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::insert zvec_vectors prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, stmt_id);
        const std::string blob = to_blob(vec);
        sqlite3_bind_blob(h.get(), 3, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(h.get(), 4, pre_rowid);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::insert zvec_vectors step");
        tx_guard->commit();
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            pending_outer_tx_[std::string(tenant_id)][std::string(stmt_id)] = PendingSyncEntry{
                conn.raw(),
                ++sync_generation_,
                /*is_remove=*/false,
                /*clean_bare=*/true,
                /*has_pre_state=*/true,
                pre_rowid,
                pre_deleted,
            };
            persist_pending_sync_locked();
        }
        return;
    }

    // Inspect prior state BEFORE mutating SQLite or zvec so failed legacy-alias
    // cleanup or SQLite commit can restore or quarantine encoded_pk accurately.
    std::optional<std::vector<float>> prev_scoped_vec;
    std::optional<std::vector<float>> prev_bare_vec;
    bool bare_belongs_to_other_doc = false;
    bool bare_may_exist = false;
    bool has_quarantined_prior = false;
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        if (const auto qit = quarantined_pks_.find(encoded_pk); qit != quarantined_pks_.end()) {
            has_quarantined_prior = true;
            prev_scoped_vec = qit->second.prior_vec;
        }
        if (has_legacy_alias) {
            if (const auto bqit = quarantined_pks_.find(std::string(stmt_id));
                bqit != quarantined_pks_.end() &&
                bqit->second.tenant_id == tenant_id &&
                bqit->second.prior_vec.has_value()) {
                prev_bare_vec = bqit->second.prior_vec;
            }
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
                    const auto bare_sid = it->second->get<std::string>(kStmtIdField);
                    if ((bare_tenant.has_value() && *bare_tenant != tenant_id) ||
                        (bare_sid.has_value() && !bare_sid->empty() && *bare_sid != stmt_id)) {
                        bare_belongs_to_other_doc = true;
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
                const auto mrow = fetch_single_sqlite_mirror_row(
                    conn.raw(), tenant_id, stmt_id, has_deleted_col, dim_,
                    "ZvecVectorIndex::insert prior select prepare");
                if (mrow.kind == SqliteMirrorKind::kLive) {
                    prev_scoped_vec = mrow.vec;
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
                if (quarantined_pks_.erase(encoded_pk) > 0U) {
                    persist_pending_sync_locked();
                }
            }
            return std::nullopt;
        }
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            quarantined_pks_[encoded_pk] = QuarantinedEntry{
                std::string(tenant_id),
                std::string(stmt_id),
                target_prior,
            };
            persist_pending_sync_locked();
        }
        return rollback_detail;
    };

    // Always Upsert encoded_pk FIRST and Delete bare legacy alias SECOND:
    // if Upsert fails, bare_pk is untouched; if Delete fails, restore encoded_pk
    // to its prior state or durably quarantine it so stale writes never leak.
    upsert_scoped();

    bool deleted_bare_alias = false;
    if (has_legacy_alias && bare_may_exist && !bare_belongs_to_other_doc) {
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
            if (deleted_bare_alias && prev_bare_vec.has_value()) {
                // Restore bare alias unconditionally (whether or not a scoped prior also existed).
                zvec::Doc bdoc;
                bdoc.set_pk(std::string(stmt_id));
                bdoc.set<std::string>("tenant_id", std::string(tenant_id));
                bdoc.set<std::vector<float>>(kVecField, *prev_bare_vec);
                std::vector<zvec::Doc> bdocs{std::move(bdoc)};
                auto br = coll_->Upsert(bdocs);
                restored_bare = br.has_value() && !br.value().empty() && br.value()[0].ok();
                if (!restored_bare) {
                    std::lock_guard<std::mutex> state_lock(state_mu_);
                    quarantined_pks_[std::string(stmt_id)] = QuarantinedEntry{
                        std::string(tenant_id),
                        std::string(stmt_id),
                        *prev_bare_vec,
                    };
                    persist_pending_sync_locked();
                }
            }
            const bool fell_back_to_bare_in_encoded =
                !restored_bare && deleted_bare_alias &&
                prev_bare_vec.has_value() && !prev_scoped_vec.has_value();
            const auto fallback_target =
                fell_back_to_bare_in_encoded ? prev_bare_vec : prev_scoped_vec;
            const auto enc_rb_err =
                restore_or_quarantine_encoded(/*allow_bare_fallback=*/false, fallback_target);
            if (!enc_rb_err.has_value() && fell_back_to_bare_in_encoded) {
                std::lock_guard<std::mutex> state_lock(state_mu_);
                if (const auto bq = quarantined_pks_.find(std::string(stmt_id));
                    bq != quarantined_pks_.end() && bq->second.tenant_id == tenant_id) {
                    quarantined_pks_.erase(bq);
                    persist_pending_sync_locked();
                }
            }
            throw;
        }
    }

    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        bool changed = (quarantined_pks_.erase(encoded_pk) > 0U);
        if (has_legacy_alias && !bare_belongs_to_other_doc) {
            if (const auto bq = quarantined_pks_.find(std::string(stmt_id));
                bq != quarantined_pks_.end() && bq->second.tenant_id == tenant_id) {
                quarantined_pks_.erase(bq);
                changed = true;
            }
        }
        if (auto tit = pending_outer_tx_.find(std::string(tenant_id));
            tit != pending_outer_tx_.end()) {
            if (tit->second.erase(std::string(stmt_id)) > 0U) {
                changed = true;
                if (tit->second.empty()) {
                    pending_outer_tx_.erase(tit);
                }
            }
        }
        if (changed || sync_file_dirty_) {
            persist_pending_sync_locked();
        }
    }
}

std::vector<ScoredId> ZvecVectorIndex::search_topk(persistence::Connection& conn,
                                                   const std::vector<float>& query,
                                                   int k, const SearchScope& scope) {
    if (k <= 0) return {};

    // ① tenant allowlist 防 filter 注入(跨租户绕过)。
    validate_tenant_filter_id(scope.tenant_id);

    // Retry any previously blocked sidecar write before serving queries.
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        if (sync_file_dirty_) {
            persist_pending_sync_locked();
        }
    }

    // Flush any committed outer-transaction writes belonging to this connection or
    // loaded from disk after restart before running KNN.
    reconcile_pending_outer_tx(conn, scope.tenant_id);

    std::unordered_map<std::string, QuarantinedEntry> quarantined;
    std::unordered_map<std::string, PendingSyncEntry> pending_entries;
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        quarantined = quarantined_pks_;
        if (const auto tit = pending_outer_tx_.find(scope.tenant_id);
            tit != pending_outer_tx_.end()) {
            pending_entries = tit->second;
        }
    }
    auto is_visible_pending = [&](const std::string& sid,
                                  std::int64_t actual_rowid,
                                  int actual_deleted) -> bool {
        const auto pit = pending_entries.find(sid);
        if (pit == pending_entries.end() || !pit->second.clean_bare) {
            return false;
        }
        if (!pit->second.has_pre_state) {
            return true;
        }
        return (actual_rowid != pit->second.pre_rowid) ||
               (actual_deleted != pit->second.pre_deleted);
    };

    const bool has_zvec_table = persistence::detail::table_exists(conn.raw(), "zvec_vectors");
    const bool has_deleted_col =
        has_zvec_table && persistence::detail::column_exists(conn.raw(), "zvec_vectors", "deleted");

    std::optional<std::unordered_map<std::string, std::string>> hash_to_stmt_id;
    auto resolve_doc_stmt_id = [&](const zvec::Doc& doc) -> std::optional<std::string> {
        const std::string pk = doc.pk();
        std::string stored_sid = doc.get<std::string>(kStmtIdField).value_or("");
        if (stored_sid.empty() && detail::is_strict_hashed_zvec_pk(pk) && has_zvec_table) {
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

    // Precompute virtual/restored candidates for any quarantined keys belonging to
    // this tenant that carry a prior vector (ensures both un-restorable bare keys
    // AND quarantined scoped keys crowded outside zvec's top-fetch_k remain top-k).
    std::vector<std::pair<std::string, double>> quarantined_injected;
    for (const auto& [qpk, qentry] : quarantined) {
        if (!qentry.prior_vec.has_value()) continue;
        std::string qsid;
        if (!qentry.tenant_id.empty()) {
            if (qentry.tenant_id != scope.tenant_id) continue;
            qsid = qentry.stmt_id;
        } else {
            auto dec = detail::decode_zvec_statement_id(qpk, scope.tenant_id);
            if (!dec || dec->empty()) continue;
            qsid = std::move(*dec);
        }
        if (!qsid.empty()) {
            quarantined_injected.emplace_back(std::move(qsid), cosine(query, *qentry.prior_vec));
        }
    }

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
        if (docs.empty() && quarantined_injected.empty()) {
            if (has_zvec_table &&
                (!pending_entries.empty() ||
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
        bool adjusted_scores = !quarantined_injected.empty();
        double min_native_score = std::numeric_limits<double>::infinity();
        for (const auto& d : docs) {
            const double raw_score = 1.0 - static_cast<double>(d->score());
            if (raw_score < min_native_score) {
                min_native_score = raw_score;
            }
            const std::string pk = d->pk();
            auto stmt_id = resolve_doc_stmt_id(*d);
            if (!stmt_id || stmt_id->empty()) continue;
            const bool is_scoped =
                (pk == detail::encode_zvec_primary_key(scope.tenant_id, *stmt_id));
            double score = raw_score;
            if (const auto qit = quarantined.find(pk); qit != quarantined.end()) {
                if (!qit->second.prior_vec.has_value()) {
                    continue;
                }
                score = cosine(query, *qit->second.prior_vec);
                adjusted_scores = true;
            }
            cand.push_back({std::move(*stmt_id), score, is_scoped});
        }
        if (cand.empty() && pending_entries.empty() && quarantined_injected.empty()) {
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
        scope_check_ids.reserve(cand.size() + pending_entries.size() + quarantined_injected.size());
        std::unordered_set<std::string> scope_check_seen;
        for (const auto& c : cand) {
            if (scope_check_seen.insert(c.stmt_id).second) {
                scope_check_ids.push_back(c.stmt_id);
            }
        }
        for (const auto& [psid, pentry] : pending_entries) {
            (void)pentry;
            if (scope_check_seen.insert(psid).second) {
                scope_check_ids.push_back(psid);
            }
        }
        for (const auto& [qsid, qscore] : quarantined_injected) {
            (void)qscore;
            if (scope_check_seen.insert(qsid).second) {
                scope_check_ids.push_back(qsid);
            }
        }

        // ② SQL 精过滤 scope, 逐字对齐 SqliteBlobVectorIndex。分批防超 SQLite 参数上限。
        const auto passed = filter_statement_ids_by_scope(
            conn.raw(), scope, scope_check_ids, kSqlBatch, "ZvecVectorIndex::search_topk prepare");

        std::unordered_map<std::string, ZvecMirrorScoreMeta> zv_scores;
        bool detected_drift = false;
        if (has_zvec_table && !passed.empty()) {
            std::vector<std::string> passed_list(passed.begin(), passed.end());
            zv_scores = fetch_zvec_vectors_scores(
                conn.raw(), scope.tenant_id, has_deleted_col, passed_list, query, kSqlBatch,
                "ZvecVectorIndex::search_topk rescore prepare");
        }
        std::unordered_set<std::string> visible_pending_sids;
        if (has_zvec_table) {
            for (const auto& [psid, pentry] : pending_entries) {
                (void)pentry;
                const auto zit = zv_scores.find(psid);
                if (zit != zv_scores.end() &&
                    is_visible_pending(psid, zit->second.rowid, zit->second.deleted)) {
                    visible_pending_sids.insert(psid);
                }
            }
        }

        std::unordered_map<std::string, double> best_by_id;
        best_by_id.reserve(passed.size());
        std::vector<std::string> order;
        order.reserve(passed.size());
        for (const auto& c : cand) {
            if (!passed.contains(c.stmt_id)) continue;
            double eff_score = c.score;
            if (has_zvec_table && (c.is_scoped || visible_pending_sids.contains(c.stmt_id))) {
                if (const auto zit = zv_scores.find(c.stmt_id); zit != zv_scores.end()) {
                    if (std::abs(zit->second.score - c.score) > kDriftTolerance) {
                        detected_drift = true;
                    }
                    eff_score = zit->second.score;
                    adjusted_scores = true;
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
            for (const auto& psid : visible_pending_sids) {
                if (!passed.contains(psid)) continue;
                const auto zit = zv_scores.find(psid);
                if (zit == zv_scores.end()) continue;
                auto [it, inserted] = best_by_id.emplace(psid, zit->second.score);
                if (inserted) {
                    order.push_back(psid);
                    adjusted_scores = true;
                } else if (zit->second.score > it->second) {
                    it->second = zit->second.score;
                    adjusted_scores = true;
                }
            }
        }
        for (const auto& [qsid, qscore] : quarantined_injected) {
            if (!passed.contains(qsid)) continue;
            if (has_zvec_table && visible_pending_sids.contains(qsid)) {
                continue;
            }
            auto [it, inserted] = best_by_id.emplace(qsid, qscore);
            if (inserted) {
                order.push_back(qsid);
                adjusted_scores = true;
            } else if (qscore > it->second) {
                it->second = qscore;
                adjusted_scores = true;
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
        const bool need_more_candidates =
            static_cast<int>(out.size()) < k ||
            (adjusted_scores && !docs.empty() && !out.empty() &&
             (out.back().score + 1e-5 < min_native_score));
        if (!need_more_candidates || static_cast<int>(docs.size()) < fetch_k) {
            break;
        }
        if (fetch_k >= cap) {
            hit_fetch_cap = true;
            if (need_more_candidates) {
                force_exact_scan = true;
            }
            break;
        }
        fetch_k = (fetch_k > cap / 2) ? cap : (fetch_k * 2);
    }
    if ((hit_fetch_cap && static_cast<int>(out.size()) < k) || force_exact_scan) {
        std::unordered_set<std::string> zv_all_ids;
        std::unordered_set<std::string> visible_pending_exact;
        std::unordered_set<std::string> tombstoned_ids;
        std::unordered_set<std::string> sv_all_ids;
        std::unordered_map<std::string, double> exact_by_id;
        if (has_zvec_table) {
            {
                const char* z_sql = has_deleted_col
                    ? "SELECT stmt_id, COALESCE(deleted, 0), _rowid_ FROM zvec_vectors WHERE tenant_id = ?1"
                    : "SELECT stmt_id, 0, _rowid_ FROM zvec_vectors WHERE tenant_id = ?1";
                sqlite3_stmt* zraw = nullptr;
                if (sqlite3_prepare_v2(conn.raw(), z_sql, -1, &zraw, nullptr) != SQLITE_OK) {
                    throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::search_topk zvec ids");
                }
                StmtHandle zh(zraw);
                bind_sv(zh.get(), 1, scope.tenant_id);
                while (sqlite3_step(zh.get()) == SQLITE_ROW) {
                    std::string sid = column_text_exact(zh.get(), 0);
                    const int deleted_flag = sqlite3_column_int(zh.get(), 1);
                    const std::int64_t rid = sqlite3_column_int64(zh.get(), 2);
                    if (!sid.empty()) {
                        if (deleted_flag != 0) tombstoned_ids.insert(sid);
                        if (is_visible_pending(sid, rid, deleted_flag)) {
                            visible_pending_exact.insert(sid);
                        }
                        zv_all_ids.insert(std::move(sid));
                    }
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
                exact_by_id.emplace(std::move(sid), cosine(query, from_blob(blob)));
            }
        } else if (persistence::detail::table_exists(conn.raw(), "statement_vectors")) {
            for (const auto& item : SqliteBlobVectorIndex().search_topk(conn, query, k, scope)) {
                exact_by_id.emplace(item.stmt_id, item.score);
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
        // vectors AND surviving bare legacy alias vectors remain searchable (while
        // zvec_vectors tombstones, quarantined rollbacks, and pending outer-tx writes
        // stay governed by SQLite).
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
                if (tombstoned_ids.contains(*stmt_id)) {
                    continue;
                }
                if (has_zvec_table && visible_pending_exact.contains(*stmt_id) &&
                    zv_all_ids.contains(*stmt_id)) {
                    // Pending replacement visibly committed/active in zvec_vectors overrides obsolete zvec/bare doc.
                    continue;
                }
                const bool is_scoped =
                    (pk == detail::encode_zvec_primary_key(scope.tenant_id, *stmt_id));
                if (is_scoped &&
                    (zv_all_ids.contains(*stmt_id) || sv_all_ids.contains(*stmt_id) ||
                     exact_by_id.contains(*stmt_id))) {
                    continue;
                }
                double score = 1.0 - static_cast<double>(d->score());
                if (const auto qit = quarantined.find(pk); qit != quarantined.end()) {
                    if (!qit->second.prior_vec.has_value()) {
                        continue;
                    }
                    score = cosine(query, *qit->second.prior_vec);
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
        for (const auto& [qsid, qscore] : quarantined_injected) {
            if (tombstoned_ids.contains(qsid)) continue;
            if (has_zvec_table && visible_pending_exact.contains(qsid) &&
                zv_all_ids.contains(qsid)) {
                continue;
            }
            auto [it, inserted] = ext_candidates.emplace(qsid, qscore);
            if (!inserted && qscore > it->second) {
                it->second = qscore;
            }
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
                if (!ext_passed.contains(sid)) continue;
                const double sc = ext_candidates[sid];
                auto [it, inserted] = exact_by_id.emplace(sid, sc);
                if (!inserted && sc > it->second) {
                    it->second = sc;
                }
            }
        }
        std::vector<ScoredId> exact;
        exact.reserve(exact_by_id.size());
        for (const auto& [sid, sc] : exact_by_id) {
            exact.push_back({sid, sc});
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
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        bool changed = false;
        for (const auto& pk : cleared_pks) {
            if (quarantined_pks_.erase(pk) > 0U) changed = true;
        }
        for (auto it = quarantined_pks_.begin(); it != quarantined_pks_.end();) {
            if (it->second.tenant_id == tenant_id &&
                !failed_keys.contains(it->first) &&
                (skip_stmt_ids == nullptr || !skip_stmt_ids->contains(it->second.stmt_id))) {
                it = quarantined_pks_.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (skip_stmt_ids == nullptr && failed_keys.empty()) {
            if (pending_outer_tx_.erase(std::string(tenant_id)) > 0U) changed = true;
        } else if (auto tit = pending_outer_tx_.find(std::string(tenant_id));
                   tit != pending_outer_tx_.end()) {
            for (const auto& sid : cleared_sids) {
                if (tit->second.erase(sid) > 0U) changed = true;
            }
            if (tit->second.empty()) {
                pending_outer_tx_.erase(tit);
            }
        }
        if (changed || sync_file_dirty_) {
            persist_pending_sync_locked();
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
    std::lock_guard<std::mutex> write_lock(write_mu_);

    // Inside an outer SQLite transaction, write only to ACID SQLite zvec_vectors
    // and defer external zvec deletion until after outer commit.
    if (in_outer_tx) {
        bool has_existing_pre = false;
        std::int64_t pre_rowid = 0;
        int pre_deleted = 0;
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            if (const auto tit = pending_outer_tx_.find(std::string(tenant_id));
                tit != pending_outer_tx_.end()) {
                if (const auto sit = tit->second.find(std::string(stmt_id));
                    sit != tit->second.end() && sit->second.clean_bare &&
                    sit->second.has_pre_state) {
                    has_existing_pre = true;
                    pre_rowid = sit->second.pre_rowid;
                    pre_deleted = sit->second.pre_deleted;
                }
            }
        }
        if (!has_existing_pre) {
            const auto pre_row = fetch_single_sqlite_mirror_row(
                conn.raw(), tenant_id, stmt_id, has_deleted_col, dim_,
                "ZvecVectorIndex::remove pre-state select");
            pre_rowid = pre_row.rowid;
            pre_deleted = pre_row.deleted;
        }
        const char* sql = has_deleted_col
            ? "INSERT OR REPLACE INTO zvec_vectors(_rowid_, tenant_id, stmt_id, vector_blob, deleted) "
              "VALUES(MAX(COALESCE((SELECT MAX(_rowid_) FROM zvec_vectors), 0), ?3) + 1, "
              "?1, ?2, X'', 1)"
            : "DELETE FROM zvec_vectors WHERE tenant_id=?1 AND stmt_id=?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::remove zvec_vectors prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, stmt_id);
        if (has_deleted_col) {
            sqlite3_bind_int64(h.get(), 3, pre_rowid);
        }
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(conn.raw(), "ZvecVectorIndex::remove zvec_vectors step");
        tx_guard->commit();
        {
            std::lock_guard<std::mutex> state_lock(state_mu_);
            pending_outer_tx_[std::string(tenant_id)][std::string(stmt_id)] = PendingSyncEntry{
                conn.raw(),
                ++sync_generation_,
                /*is_remove=*/true,
                /*clean_bare=*/true,
                /*has_pre_state=*/has_deleted_col || (pre_rowid != 0),
                pre_rowid,
                pre_deleted,
            };
            persist_pending_sync_locked();
        }
        return;
    }

    const std::string encoded_pk = detail::encode_zvec_primary_key(tenant_id, stmt_id);
    const bool has_legacy_alias =
        (std::string_view(encoded_pk) != stmt_id) &&
        detail::is_valid_zvec_pk(stmt_id) &&
        !detail::is_encoded_zvec_pk(stmt_id);

    // Snapshot prior vectors before mutating SQLite or zvec so a rejected SQLite commit
    // (e.g., deferred foreign key) can physically restore or durably preserve both keys.
    std::optional<std::vector<float>> prev_scoped_vec;
    std::optional<std::vector<float>> prev_bare_vec;
    bool bare_belongs_to_other_doc = false;
    bool bare_may_exist = false;
    {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        if (const auto qit = quarantined_pks_.find(encoded_pk); qit != quarantined_pks_.end()) {
            prev_scoped_vec = qit->second.prior_vec;
        }
        if (has_legacy_alias) {
            if (const auto bqit = quarantined_pks_.find(std::string(stmt_id));
                bqit != quarantined_pks_.end() &&
                bqit->second.tenant_id == tenant_id &&
                bqit->second.prior_vec.has_value()) {
                prev_bare_vec = bqit->second.prior_vec;
            }
        }
    }
    if (has_zvec_table) {
        std::vector<std::string> fetch_pks{encoded_pk};
        if (has_legacy_alias) fetch_pks.emplace_back(stmt_id);
        auto fetch = coll_->Fetch(fetch_pks, std::nullopt, /*include_vector=*/true);
        if (fetch.has_value()) {
            const auto& docs_map = fetch.value();
            if (!prev_scoped_vec.has_value()) {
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
                    const auto bt = it->second->get<std::string>("tenant_id");
                    const auto bsid = it->second->get<std::string>(kStmtIdField);
                    if ((bt.has_value() && *bt != tenant_id) ||
                        (bsid.has_value() && !bsid->empty() && *bsid != stmt_id)) {
                        bare_belongs_to_other_doc = true;
                    } else {
                        bare_may_exist = true;
                        const auto v = it->second->get<std::vector<float>>(kVecField);
                        if (v.has_value() && static_cast<int>(v->size()) == dim_) {
                            prev_bare_vec = *v;
                        }
                    }
                }
            }
        } else if (fetch.error().code() == zvec::StatusCode::NOT_SUPPORTED) {
            bare_may_exist = has_legacy_alias;
            if (!prev_scoped_vec.has_value()) {
                const auto mrow = fetch_single_sqlite_mirror_row(
                    conn.raw(), tenant_id, stmt_id, has_deleted_col, dim_,
                    "ZvecVectorIndex::remove prior select prepare");
                if (mrow.kind == SqliteMirrorKind::kLive) {
                    prev_scoped_vec = mrow.vec;
                }
            }
        }
    } else {
        bare_may_exist = has_legacy_alias;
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

    // Delete the tenant-scoped key, plus the pre-v1 bare alias only when it is a
    // distinct, non-encoded, valid zvec PK owned by this statement.
    std::vector<std::string> pks{encoded_pk};
    const bool deleting_bare = has_legacy_alias && bare_may_exist && !bare_belongs_to_other_doc;
    if (deleting_bare) {
        pks.emplace_back(stmt_id);
    }
    auto r = coll_->Delete(pks);
    if (tx_guard.has_value()) {
        try {
            tx_guard->commit();
        } catch (...) {
            bool restored_scoped = !prev_scoped_vec.has_value();
            if (prev_scoped_vec.has_value()) {
                std::vector<zvec::Doc> docs{make_zvec_doc(
                    encoded_pk, tenant_id, stmt_id, *prev_scoped_vec, has_stmt_id_field_)};
                auto ur = coll_->Upsert(docs);
                restored_scoped = ur.has_value() && !ur.value().empty() && ur.value()[0].ok();
            }
            bool restored_bare = !(deleting_bare && prev_bare_vec.has_value());
            if (deleting_bare && prev_bare_vec.has_value()) {
                zvec::Doc bdoc;
                bdoc.set_pk(std::string(stmt_id));
                bdoc.set<std::string>("tenant_id", std::string(tenant_id));
                bdoc.set<std::vector<float>>(kVecField, *prev_bare_vec);
                std::vector<zvec::Doc> bdocs{std::move(bdoc)};
                auto br = coll_->Upsert(bdocs);
                restored_bare = br.has_value() && !br.value().empty() && br.value()[0].ok();
            }
            if (!restored_scoped || !restored_bare) {
                std::lock_guard<std::mutex> state_lock(state_mu_);
                if (!restored_scoped && prev_scoped_vec.has_value()) {
                    quarantined_pks_[encoded_pk] = QuarantinedEntry{
                        std::string(tenant_id),
                        std::string(stmt_id),
                        *prev_scoped_vec,
                    };
                    pending_outer_tx_[std::string(tenant_id)][std::string(stmt_id)] =
                        PendingSyncEntry{
                            nullptr,
                            ++sync_generation_,
                            /*is_remove=*/false,
                            /*clean_bare=*/false,
                            /*has_pre_state=*/false,
                            /*pre_rowid=*/0,
                            /*pre_deleted=*/0,
                        };
                }
                if (!restored_bare && prev_bare_vec.has_value()) {
                    quarantined_pks_[std::string(stmt_id)] = QuarantinedEntry{
                        std::string(tenant_id),
                        std::string(stmt_id),
                        *prev_bare_vec,
                    };
                }
                persist_pending_sync_locked();
            }
            throw;
        }
    }
    if (!r.has_value())
        throw std::runtime_error("ZvecVectorIndex::remove: " + r.error().message());
    const auto& statuses = r.value();
    std::vector<std::string> deleted_pks;
    std::optional<std::string> first_err;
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
        bool changed = false;
        for (const auto& pk : deleted_pks) {
            if (quarantined_pks_.erase(pk) > 0U) changed = true;
        }
        if (has_legacy_alias && !bare_belongs_to_other_doc && !first_err.has_value()) {
            if (const auto bq = quarantined_pks_.find(std::string(stmt_id));
                bq != quarantined_pks_.end() && bq->second.tenant_id == tenant_id) {
                quarantined_pks_.erase(bq);
                changed = true;
            }
        }
        if (auto tit = pending_outer_tx_.find(std::string(tenant_id));
            tit != pending_outer_tx_.end()) {
            if (tit->second.erase(std::string(stmt_id)) > 0U) {
                changed = true;
                if (tit->second.empty()) {
                    pending_outer_tx_.erase(tit);
                }
            }
        }
        if (changed || sync_file_dirty_) {
            persist_pending_sync_locked();
        }
    }
    if (first_err.has_value()) {
        throw std::runtime_error(*first_err);
    }
}

}  // namespace starling::vector
