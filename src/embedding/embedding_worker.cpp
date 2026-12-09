// embedding_worker.cpp -- M0.9 EmbeddingWorker (spec §3.4/§5).
//
// Scan-driven asynchronous embedding, OFF the synchronous write path. The
// runtime drives tick_one_batch serially (like the Replay idle tick). Each
// batch: LEFT JOIN scans statements lacking a (non-failed/under-retry) vector,
// embeds them, finds existing neighbors via search_topk, runs pattern
// separation, then atomically (SAVEPOINT) writes statement_vectors +
// MAY_OVERLAP_WITH soft edges + a vector.embedded outbox event. Transient
// embed failures mark status='failed' with a bumped retry_count for backoff.

#include "starling/embedding/embedding_worker.hpp"

#include "starling/bus/bus_event.hpp"
#include "starling/bus/outbox_writer.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/vector/pattern_separator.hpp"
#include "starling/vector/vector_math.hpp"
#include "starling/vector/source_vector_index.hpp"
#include "starling/extractor/claim_contract.hpp"

#include <algorithm>
#include "starling/store/sqlite_graph_store.hpp"

#include <sqlite3.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace starling::embedding {

namespace {

using starling::bus::BusEvent;
using starling::bus::OutboxWriter;
using starling::bus::compute_idempotency_key;
using starling::bus::compute_window_bucket;
using starling::persistence::detail::bind_sv;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;

// render_text: deterministic text fed to the embedder. Mirrors the test seed.
std::string render_text(std::string_view subject_id, std::string_view predicate,
                        std::string_view object_value) {
    std::string out;
    out.reserve(subject_id.size() + predicate.size() + object_value.size() + 2);
    out.append(subject_id);
    out.push_back(' ');
    out.append(predicate);
    out.push_back(' ');
    out.append(object_value);
    return out;
}

// emit_event helper (mirrors projection_maintainer.cpp). MUST run inside an
// open transaction/savepoint so OutboxWriter's at-least-once guarantee holds.
void emit_event(persistence::Connection& conn, std::string_view event_type,
                std::string_view primary_id, std::string_view aggregate_id,
                std::string_view tenant_id, std::string payload_json) {
    BusEvent ev;
    ev.tenant_id = std::string(tenant_id);
    ev.event_type = std::string(event_type);
    ev.primary_id = std::string(primary_id);
    ev.aggregate_id = std::string(aggregate_id);
    const std::string window_bucket =
        compute_window_bucket(event_type, std::chrono::system_clock::now());
    const std::string canonical_key =
        std::string(tenant_id) + ":" + std::string(primary_id);
    ev.idempotency_key = compute_idempotency_key(
        event_type, aggregate_id, canonical_key, /*causation_root=*/"", window_bucket);
    ev.payload_json = std::move(payload_json);
    OutboxWriter ow(conn);
    ow.append(ev);
}

// Pending row collected from the scan (snapshot — no nested writes in cursor).
struct PendingRow {
    std::string id;
    std::string tenant_id;
    std::string subject_id;
    std::string predicate;
    std::string object_value;
    int retry_count = 0;
};

std::string col_text(sqlite3_stmt* s, int i) {
    return persistence::detail::column_text_exact(s, i);
}

// Mark a transient embed failure: UPSERT status='failed', bump retry_count.
void mark_failed(persistence::Connection& conn, const PendingRow& row,
                 int dim, const std::string& model, std::string_view now_iso) {
    const char* sql =
        "INSERT INTO statement_vectors"
        "(stmt_id,tenant_id,dim,model,status,retry_count,last_attempt_at)"
        " VALUES(?,?,?,?,'failed',1,?)"
        " ON CONFLICT(tenant_id,stmt_id) DO UPDATE SET"
        "   status='failed',"
        "   retry_count=retry_count+1,"
        "   last_attempt_at=excluded.last_attempt_at";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(conn.raw(), "embedding_worker: mark_failed prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, row.id);
    bind_sv(h.get(), 2, row.tenant_id);
    sqlite3_bind_int(h.get(), 3, dim);
    bind_sv(h.get(), 4, model);
    bind_sv(h.get(), 5, now_iso);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(conn.raw(), "embedding_worker: mark_failed step");
}

bool valid_vector(sqlite3_stmt* row, int column, int dim) {
    if (sqlite3_column_type(row, column) != SQLITE_BLOB ||
        sqlite3_column_bytes(row, column) != static_cast<int64_t>(dim) * static_cast<int64_t>(sizeof(float))) return false;
    const auto* bytes = static_cast<const unsigned char*>(sqlite3_column_blob(row, column));
    if (!bytes) return false;
    bool nonzero = false;
    for (int i = 0; i < dim; ++i) {
        float value;
        std::memcpy(&value, bytes + static_cast<size_t>(i) * sizeof(float), sizeof(float));
        if (!std::isfinite(value)) return false;
        nonzero |= value != 0.0F;
    }
    return nonzero;
}

EmbeddingHealth read_health(sqlite3* db, int dim, std::string_view model, int max_retry) {
    if (dim <= 0 || model.empty() || max_retry <= 0)
        throw std::invalid_argument("embedding health: invalid model/dimension/retry policy");
    const char* sql =
        "SELECT v.stmt_id,v.status,v.retry_count,v.dim,v.model,v.raw_embedding,v.index_vector "
        "FROM statements s LEFT JOIN statement_vectors v "
        "ON v.stmt_id=s.id AND v.tenant_id=s.tenant_id "
        "WHERE s.consolidation_state NOT IN ('archived','forgotten')";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "embedding health: prepare");
    StmtHandle stmt(raw);
    EmbeddingHealth result;
    int code;
    while ((code = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        ++result.total;
        if (sqlite3_column_type(stmt.get(), 0) == SQLITE_NULL) { ++result.missing; continue; }
        const auto status = col_text(stmt.get(), 1);
        const auto retry = sqlite3_column_int64(stmt.get(), 2);
        if (sqlite3_column_type(stmt.get(), 2) != SQLITE_INTEGER || retry < 0) {
            ++result.invalid;
        } else if (status == "failed" && retry > 0) {
            if (retry < max_retry) ++result.retryable_failed;
            else ++result.exhausted;
        } else if (status == "embedded" && retry == 0 &&
                   sqlite3_column_type(stmt.get(), 3) == SQLITE_INTEGER &&
                   sqlite3_column_int64(stmt.get(), 3) == dim && col_text(stmt.get(), 4) == model &&
                   valid_vector(stmt.get(), 5, dim) && valid_vector(stmt.get(), 6, dim)) {
            ++result.embedded;
        } else {
            ++result.invalid;
        }
    }
    if (code != SQLITE_DONE) throw make_sqlite_error(db, "embedding health: step");
    return result;
}

}  // namespace

std::string EmbeddingHealth::to_json() const {
    return nlohmann::json{{"schema", "embedding-health-v1"}, {"total", total}, {"embedded", embedded},
        {"missing", missing}, {"retryable_failed", retryable_failed}, {"exhausted", exhausted},
        {"invalid", invalid}, {"complete", complete()}}.dump();
}

EmbeddingHealth EmbeddingWorker::health(persistence::Connection& conn) const {
    return read_health(conn.raw(), embedder_.dim(), embedder_.model(), cfg_.max_retry);
}

EmbeddingHealth frozen_embedding_health(const std::filesystem::path& path, int dim,
                                        std::string_view model, int max_retry) {
    const auto filename = std::filesystem::absolute(path).string();
    if (!std::filesystem::is_regular_file(path) || std::filesystem::exists(filename + "-wal") ||
        std::filesystem::exists(filename + "-shm"))
        throw std::invalid_argument("embedding health: database is not frozen");
    // URI 编码路径；immutable 仅用于上述冻结边界，避免 WAL-mode 头触发 sidecar 写入。
    constexpr char hex[] = "0123456789ABCDEF";
    std::string uri = "file:";
    for (const char ch : filename) {
        const auto byte = static_cast<unsigned char>(ch);
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
            (byte >= '0' && byte <= '9') || byte == '/' || byte == '-' || byte == '_' || byte == '.')
            uri.push_back(ch);
        else { uri.push_back('%'); uri.push_back(hex[byte >> 4]); uri.push_back(hex[byte & 15]); }
    }
    uri += "?mode=ro&immutable=1";
    sqlite3* raw = nullptr;
    const int code = sqlite3_open_v2(uri.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    persistence::SqliteHandle db(raw);
    if (code != SQLITE_OK) throw make_sqlite_error(db.get(), "embedding health: frozen open");
    persistence::register_sqlite_functions(db.get());
    return read_health(db.get(), dim, model, max_retry);
}

EmbeddingStats EmbeddingWorker::tick_one_batch(persistence::Connection& conn,
                                               std::string_view now_iso) {
    EmbeddingStats stats;

    // 1. Scan pending statements (collect first; don't nest writes in cursor).
    std::vector<PendingRow> pending;
    {
        const char* sql =
            "SELECT s.id, s.tenant_id, s.subject_id, s.predicate, s.object_value, "
            "       COALESCE(v.retry_count,0) "
            "FROM statements s "
            "LEFT JOIN statement_vectors v ON v.stmt_id = s.id AND v.tenant_id = s.tenant_id "
            "WHERE s.consolidation_state NOT IN ('archived','forgotten') "
            "  AND (v.stmt_id IS NULL OR (v.status='failed' AND v.retry_count < ?)) "
            "LIMIT ?";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(conn.raw(), "embedding_worker: scan prepare");
        StmtHandle h(raw);
        sqlite3_bind_int(h.get(), 1, cfg_.max_retry);
        sqlite3_bind_int(h.get(), 2, cfg_.batch_size);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            PendingRow row;
            row.id           = col_text(h.get(), 0);
            row.tenant_id    = col_text(h.get(), 1);
            row.subject_id   = col_text(h.get(), 2);
            row.predicate    = col_text(h.get(), 3);
            row.object_value = col_text(h.get(), 4);
            row.retry_count  = sqlite3_column_int(h.get(), 5);
            pending.push_back(std::move(row));
        }
    }

    if (pending.empty()) {
        // 语句分支无事可做，但来源 lane 仍要跑——两个分支各自独立扫描，
        // 用一个 early return 会把另一条 lane 整个跳过（曾因此让 source
        // unit 永远停在 pending）。
        const EmbeddingStats source_stats = tick_source_units(conn, now_iso);
        stats.source_embedded += source_stats.source_embedded;
        stats.source_failed += source_stats.source_failed;
        return stats;
    }

    const int dim = embedder_.dim();
    const std::string model = embedder_.model();

    // 2. Render every pending text up-front.
    std::vector<std::string> texts;
    texts.reserve(pending.size());
    for (const auto& row : pending) {
        texts.push_back(render_text(row.subject_id, row.predicate, row.object_value));
    }

    // 3. Embed. Fast path = ONE batched call. Failure handling is two-tier:
    //    - transient (EmbeddingError: 429/5xx/network) is endpoint-wide → mark
    //      the whole batch failed + bump retry and return (a per-row retry would
    //      just re-fail every row);
    //    - permanent/structural (a permanent_<code> 4xx, or a result-count
    //      mismatch) → fall back to per-row embed() so healthy rows still embed
    //      and only the offending row is marked failed.
    //    Real-time invariant: runs only in the background tick; embeds whatever
    //    is pending (up to batch_size), never waiting to fill a batch.
    std::vector<std::optional<EmbeddingResult>> embeds(pending.size());
    bool batched = false;
    try {
        std::vector<EmbeddingResult> results = embedder_.embed_batch(texts);
        if (results.size() == pending.size()) {  // fail-closed: never index a short result
            for (size_t pos = 0; pos < results.size(); ++pos) {
                embeds[pos] = std::move(results[pos]);
            }
            batched = true;
        }
        // else: adapter returned the wrong count → fall through to per-row.
    } catch (const EmbeddingError&) {
        // Transient, endpoint-wide → mark all failed + retry; no per-row storm.
        for (const auto& row : pending) {
            mark_failed(conn, row, dim, model, now_iso);
            stats.failed++;
        }
        return stats;
    } catch (const std::exception&) {
        // Permanent/structural batch failure → isolate via per-row below.
        batched = false;
    }
    if (!batched) {
        for (size_t pos = 0; pos < pending.size(); ++pos) {
            try {
                embeds[pos] = embedder_.embed(std::string_view(texts[pos]));
            } catch (const std::exception&) {
                // This row can't embed (transient or permanent) → mark failed,
                // bump retry; a poison row no longer wedges its batch-mates.
                mark_failed(conn, pending[pos], dim, model, now_iso);
                stats.failed++;
            }
        }
    }

    // 4. Persist every row that embedded successfully.
    for (size_t pos = 0; pos < pending.size(); ++pos) {
        if (!embeds[pos].has_value()) {
            continue;  // failed row — already marked above
        }
        const auto& row = pending[pos];
        // NOLINTNEXTLINE(readability-identifier-length): 'er' matches the terse
        // (grandfathered) embed-write body below; renaming cascades into it.
        const EmbeddingResult& er = *embeds[pos];

        // 3. Find neighbors via search_topk; fetch their index_vectors.
        std::vector<starling::vector::ScoredId> scored = index_.search_topk(
            conn, er.vector, cfg_.top_k_neighbors,
            starling::vector::SearchScope{row.tenant_id, std::nullopt, std::nullopt, true});

        std::vector<std::pair<std::string, std::vector<float>>> neighbors;
        for (const auto& sc : scored) {
            if (sc.stmt_id == row.id) continue;  // exclude self
            const char* nsql =
                "SELECT index_vector FROM statement_vectors "
                "WHERE stmt_id=? AND tenant_id=?";
            sqlite3_stmt* nraw = nullptr;
            if (sqlite3_prepare_v2(conn.raw(), nsql, -1, &nraw, nullptr) != SQLITE_OK)
                throw make_sqlite_error(conn.raw(), "embedding_worker: neighbor fetch prepare");
            StmtHandle nh(nraw);
            bind_sv(nh.get(), 1, sc.stmt_id);
            bind_sv(nh.get(), 2, row.tenant_id);
            if (sqlite3_step(nh.get()) == SQLITE_ROW) {
                const void* bp = sqlite3_column_blob(nh.get(), 0);
                int bn = sqlite3_column_bytes(nh.get(), 0);
                if (bp && bn > 0) {
                    std::string blob(static_cast<const char*>(bp), static_cast<size_t>(bn));
                    neighbors.emplace_back(sc.stmt_id,
                                           starling::vector::from_blob(blob));
                }
            }
        }

        // 4. Pattern separation.
        starling::vector::SeparationResult sep = starling::vector::separate(
            er.vector, neighbors, cfg_.theta_sep, cfg_.strength);

        // 5. Atomic write in a SAVEPOINT (nests under any outer txn/savepoint).
        if (sqlite3_exec(conn.raw(), "SAVEPOINT emb", nullptr, nullptr, nullptr) != SQLITE_OK)
            throw make_sqlite_error(conn.raw(), "embedding_worker: SAVEPOINT emb");
        try {
            // UPSERT statement_vectors (index_vector = separated; raw = original).
            {
                const char* sql =
                    "INSERT INTO statement_vectors"
                    "(stmt_id,tenant_id,index_vector,raw_embedding,dim,model,status,retry_count,embedded_at)"
                    " VALUES(?,?,?,?,?,?,'embedded',0,?)"
                    " ON CONFLICT(tenant_id,stmt_id) DO UPDATE SET"
                    "   index_vector=excluded.index_vector,"
                    "   raw_embedding=excluded.raw_embedding,"
                    "   dim=excluded.dim,"
                    "   model=excluded.model,"
                    "   status='embedded',"
                    "   retry_count=0,"
                    "   embedded_at=excluded.embedded_at";
                sqlite3_stmt* raw = nullptr;
                if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
                    throw make_sqlite_error(conn.raw(), "embedding_worker: upsert vector prepare");
                StmtHandle h(raw);
                bind_sv(h.get(), 1, row.id);
                bind_sv(h.get(), 2, row.tenant_id);
                const std::string ivec = starling::vector::to_blob(sep.index_vector);
                const std::string rvec = starling::vector::to_blob(er.vector);
                sqlite3_bind_blob(h.get(), 3, ivec.data(), static_cast<int>(ivec.size()), SQLITE_TRANSIENT);
                sqlite3_bind_blob(h.get(), 4, rvec.data(), static_cast<int>(rvec.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(h.get(), 5, er.dim);
                bind_sv(h.get(), 6, er.model);
                bind_sv(h.get(), 7, now_iso);
                if (sqlite3_step(h.get()) != SQLITE_DONE)
                    throw make_sqlite_error(conn.raw(), "embedding_worker: upsert vector step");
            }

            // MAY_OVERLAP_WITH soft edges (similarity in weight).
            // P3.b1 phase 4:边写收编进 GraphStore::insert_edge(同 conn 同事务,
            // weight=sim、metadata={"resolved":false}、created_at=now_iso 保真)。
            for (const auto& [nid, sim] : sep.overlaps) {
                store::EdgeRecord e;
                e.tenant_id     = row.tenant_id;
                e.src_id        = row.id;
                e.dst_id        = nid;
                e.edge_kind     = "MAY_OVERLAP_WITH";
                e.weight        = sim;
                e.metadata_json = R"({"resolved":false})";
                e.created_at    = now_iso;
                store::SqliteGraphStore(conn).insert_edge(e);
            }

            // vector.embedded outbox event.
            emit_event(conn, "vector.embedded", row.id, row.id, row.tenant_id, "{}");

            if (sqlite3_exec(conn.raw(), "RELEASE emb", nullptr, nullptr, nullptr) != SQLITE_OK)
                throw make_sqlite_error(conn.raw(), "embedding_worker: RELEASE emb");
        } catch (...) {
            sqlite3_exec(conn.raw(), "ROLLBACK TO emb", nullptr, nullptr, nullptr);
            sqlite3_exec(conn.raw(), "RELEASE emb", nullptr, nullptr, nullptr);
            throw;
        }

        stats.embedded++;
        stats.overlaps_created += static_cast<int>(sep.overlaps.size());
    }

    // 语句分支处理完后再跑来源分支：两者互不依赖，但共用同一 batch 预算语义。
    const EmbeddingStats source_stats = tick_source_units(conn, now_iso);
    stats.source_embedded += source_stats.source_embedded;
    stats.source_failed += source_stats.source_failed;

    return stats;
}


// ── 左脑来源 lane（形态 S §5.5）──────────────────────────────────────────────
//
// 与语句分支结构对称但语义不同：
//   - 扫描的是 source_unit_vectors 的 pending/failed 行，不是 statement_vectors；
//   - 待嵌入文本来自 engram payload 按 clause_id 切出的原文（权威元数据表只有
//     元数据，没有正文）；
//   - 不做 pattern separation / MAY_OVERLAP_WITH——那是语句语义重叠的概念，
//     原话之间没有这层关系；
//   - 成功后 retry_count 归零；失败累加，>= max_retry 后不再被扫。
//
// 模型/维度变更：已 exhausted 的行若带着旧 model 或旧 dim，重置为 pending 且
// retry_count=0。否则新模型永远轮不到它们（Codex 二轮 #10）。
EmbeddingStats EmbeddingWorker::tick_source_units(persistence::Connection& conn,
                                                  std::string_view now_iso) {
    EmbeddingStats stats;
    if (source_index_ == nullptr) {
        return stats;
    }

    const int dim = embedder_.dim();
    const std::string model = embedder_.model();

    // 1. 模型/维度变更：把不匹配的行退回 pending 并清零重试。
    {
        const char* sql =
            "UPDATE source_unit_vectors SET status='pending', retry_count=0,"
            "  last_attempt_at=NULL"
            " WHERE status IN ('embedded','failed')"
            "   AND (dim IS NOT ?1 OR model IS NOT ?2)";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(conn.raw(), "embedding_worker: source reset prepare");
        }
        StmtHandle handle(raw);
        // 不做 tenant 过滤：模型/维度是部署级事实，一次把所有租户的过期行重置。
        sqlite3_bind_int(handle.get(), 1, dim);
        bind_sv(handle.get(), 2, model);
        if (sqlite3_step(handle.get()) != SQLITE_DONE) {
            throw make_sqlite_error(conn.raw(), "embedding_worker: source reset step");
        }
    }

    // 2. 扫描待嵌入 unit。
    struct SourcePending {
        std::string tenant_id;
        std::string engram_ref;
        std::string clause_id;
    };
    std::vector<SourcePending> pending;
    {
        const char* sql =
            "SELECT v.tenant_id, v.engram_ref, v.clause_id "
            "FROM source_unit_vectors v "
            "JOIN engrams e ON e.id = v.engram_ref AND e.tenant_id = v.tenant_id "
            "WHERE (v.status = 'pending' OR (v.status = 'failed' AND v.retry_count < ?1)) "
            "  AND e.erased_at IS NULL AND e.retention_mode = 'audit_retain' "
            "  AND e.payload_inline IS NOT NULL "
            "ORDER BY v.tenant_id, v.engram_ref, v.clause_id LIMIT ?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(conn.raw(), "embedding_worker: source scan prepare");
        }
        StmtHandle handle(raw);
        sqlite3_bind_int(handle.get(), 1, cfg_.max_retry);
        sqlite3_bind_int(handle.get(), 2, cfg_.batch_size);
        while (sqlite3_step(handle.get()) == SQLITE_ROW) {
            pending.push_back(SourcePending{
                .tenant_id = col_text(handle.get(), 0),
                .engram_ref = col_text(handle.get(), 1),
                .clause_id = col_text(handle.get(), 2),
            });
        }
    }
    if (pending.empty()) {
        return stats;
    }

    // 3. 逐 unit 取原文。同一 engram 的多个 unit 只解析一次 payload。
    std::string loaded_engram;
    std::string loaded_tenant;
    std::vector<nlohmann::json> loaded_units;
    const auto units_for = [&](const SourcePending& row) -> std::vector<nlohmann::json> {
        if (row.engram_ref == loaded_engram && row.tenant_id == loaded_tenant) {
            return loaded_units;
        }
        std::vector<nlohmann::json> parsed;
        const char* sql =
            "SELECT payload_inline FROM engrams"
            " WHERE id = ?1 AND tenant_id = ?2 AND erased_at IS NULL";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(conn.raw(), "embedding_worker: payload prepare");
        }
        StmtHandle handle(raw);
        bind_sv(handle.get(), 1, row.engram_ref);
        bind_sv(handle.get(), 2, row.tenant_id);
        if (sqlite3_step(handle.get()) == SQLITE_ROW) {
            const void* bytes = sqlite3_column_blob(handle.get(), 0);
            const int length = sqlite3_column_bytes(handle.get(), 0);
            if (bytes != nullptr && length > 0) {
                const std::string payload(static_cast<const char*>(bytes),
                                          static_cast<std::size_t>(length));
                try {
                    parsed = nlohmann::json::parse(
                                 extractor::claim_source_units(payload))
                                 .get<std::vector<nlohmann::json>>();
                } catch (const std::exception&) {
                    parsed.clear();   // 损坏 payload：该 engram 的 unit 全部失败
                }
            }
        }
        loaded_engram = row.engram_ref;
        loaded_tenant = row.tenant_id;
        loaded_units = parsed;
        return parsed;
    };

    const auto mark_source_failed = [&](const SourcePending& row) {
        const char* sql =
            "UPDATE source_unit_vectors SET status='failed', retry_count=retry_count+1,"
            "  dim=?5, model=?6, last_attempt_at=?4"
            " WHERE tenant_id=?1 AND engram_ref=?2 AND clause_id=?3";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(conn.raw(), "embedding_worker: source fail prepare");
        }
        StmtHandle handle(raw);
        bind_sv(handle.get(), 1, row.tenant_id);
        bind_sv(handle.get(), 2, row.engram_ref);
        bind_sv(handle.get(), 3, row.clause_id);
        bind_sv(handle.get(), 4, now_iso);
        sqlite3_bind_int(handle.get(), 5, dim);
        bind_sv(handle.get(), 6, model);
        if (sqlite3_step(handle.get()) != SQLITE_DONE) {
            throw make_sqlite_error(conn.raw(), "embedding_worker: source fail step");
        }
        ++stats.source_failed;
    };

    const auto json_string_or = [](const nlohmann::json& obj, const char* key,
                                 std::string_view fallback = {}) {
        const auto found_key = obj.find(key);
        if (found_key != obj.end() && found_key->is_string()) {
            return found_key->get<std::string>();
        }
        return std::string(fallback);
    };

    // 4. 先解析本批待嵌入单元的原文与元数据；payload 损坏或文本为空的单元直接标记失败，
    // 不混入批量请求。
    struct EmbeddableUnit {
        SourcePending row;
        starling::vector::SourceUnitMeta meta;
        std::string text;
    };
    std::vector<EmbeddableUnit> embeddable;
    embeddable.reserve(pending.size());
    std::vector<std::string> texts;
    texts.reserve(pending.size());

    for (const auto& row : pending) {
        const auto units = units_for(row);
        const auto found = std::ranges::find_if(units, [&](const nlohmann::json& unit) {
            return json_string_or(unit, "clause_id") == row.clause_id;
        });
        if (found == units.end()) {
            mark_source_failed(row);   // unit 已不在 payload 里（擦除/重建中）
            continue;
        }
        // v3/v4 用 utterance，v1/v2 用 text；两者取其一，缺了就判失败。
        std::string text = json_string_or(*found, "utterance");
        if (text.empty()) {
            text = json_string_or(*found, "text");
        }
        if (text.empty()) {
            mark_source_failed(row);
            continue;
        }
        starling::vector::SourceUnitMeta meta;
        meta.speaker = json_string_or(*found, "speaker");
        meta.session_id = json_string_or(*found, "session_id");
        meta.observed_at = json_string_or(*found, "observed_at");
        meta.provenance = json_string_or(*found, "provenance", "source_time");
        texts.push_back(text);
        embeddable.push_back(EmbeddableUnit{
            .row = row,
            .meta = std::move(meta),
            .text = std::move(text),
        });
    }
    if (embeddable.empty()) {
        return stats;
    }

    // 5. 批量嵌入（与 tick_one_batch 对齐的双层退避）：
    //    - 瞬态端点错误（EmbeddingError：429/5xx/network）整批标失败并递增重试，不发逐行风暴；
    //    - 永久/结构性批失败或返回条数不匹配，退回逐行 embed() 隔离毒单元。
    std::vector<std::optional<EmbeddingResult>> embeds(embeddable.size());
    bool batched = false;
    try {
        std::vector<EmbeddingResult> results = embedder_.embed_batch(texts);
        if (results.size() == embeddable.size()) {
            for (std::size_t pos = 0; pos < results.size(); ++pos) {
                embeds[pos] = std::move(results[pos]);
            }
            batched = true;
        }
    } catch (const EmbeddingError&) {
        for (const auto& item : embeddable) {
            mark_source_failed(item.row);
        }
        return stats;
    } catch (const std::exception&) {
        batched = false;
    }
    if (!batched) {
        for (std::size_t pos = 0; pos < embeddable.size(); ++pos) {
            try {
                embeds[pos] = embedder_.embed(std::string_view(embeddable[pos].text));
            } catch (const std::exception&) {
                mark_source_failed(embeddable[pos].row);
            }
        }
    }

    // 6. 写回嵌入成功的单元。
    for (std::size_t pos = 0; pos < embeddable.size(); ++pos) {
        const auto& maybe_result = embeds[pos];
        if (!maybe_result.has_value()) {
            continue;
        }
        const auto& item = embeddable[pos];
        const EmbeddingResult& result = *maybe_result;
        starling::vector::SourceUnitKey key;
        key.tenant_id = item.row.tenant_id;
        key.engram_ref = item.row.engram_ref;
        key.clause_id = item.row.clause_id;
        try {
            source_index_->upsert(conn, key, item.meta, result.vector, result.model, result.dim);
            ++stats.source_embedded;
        } catch (const persistence::SqliteError&) {
            throw;
        } catch (const std::exception&) {
            mark_source_failed(item.row);
        }
    }
    return stats;
}

}  // namespace starling::embedding
