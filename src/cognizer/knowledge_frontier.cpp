#include "starling/cognizer/knowledge_frontier.hpp"

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace starling::cognizer {

namespace {

using starling::persistence::detail::bind_sv;
using starling::persistence::detail::column_exists;
using starling::persistence::detail::column_text_exact;
using starling::persistence::detail::has_embedded_nul;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::detail::table_exists;
using starling::persistence::StmtHandle;

std::string normalize_ts(std::string_view ts) {
    if (const auto norm = persistence::normalize_utc_timestamp(ts, /*require_tz=*/false)) {
        return *norm;
    }
    return std::string(ts);
}

void reject_embedded_nul(std::string_view value, std::string_view field_name) {
    if (has_embedded_nul(value)) {
        throw std::invalid_argument(std::string(field_name) + " must not contain NUL bytes");
    }
}

bool json_array_contains(std::string_view json_text, std::string_view target, bool* non_empty_out = nullptr) {
    if (non_empty_out != nullptr) *non_empty_out = false;
    if (json_text.empty()) return false;
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array() || parsed.empty()) return false;
    if (non_empty_out != nullptr) *non_empty_out = true;
    for (const auto& item : parsed) {
        if (item.is_string() && item.get_ref<const std::string&>() == target) {
            return true;
        }
    }
    return false;
}

bool evidence_mentions_engram(std::string_view evidence_json, std::string_view engram_id) {
    const auto parsed = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) return false;
    for (const auto& item : parsed) {
        if (!item.is_object()) continue;
        const auto ref_it = item.find("engram_ref");
        if (ref_it != item.end() && ref_it->is_string() &&
            ref_it->get_ref<const std::string&>() == engram_id) {
            return true;
        }
        const auto id_it = item.find("engram_id");
        if (id_it != item.end() && id_it->is_string() &&
            id_it->get_ref<const std::string&>() == engram_id) {
            return true;
        }
    }
    return false;
}

void update_earliest_ts(std::optional<std::string>& best, std::string_view candidate) {
    if (candidate.empty()) {
        return;
    }
    if (!best.has_value() || best->empty()) {
        best = std::string(candidate);
        return;
    }
    const auto cmp = persistence::try_compare_timestamps(candidate, *best);
    if (cmp.has_value()) {
        if (*cmp < 0) {
            *best = std::string(candidate);
        }
        return;
    }
    if (candidate < *best) {
        *best = std::string(candidate);
    }
}

std::string lookup_engram_created_at(sqlite3* db,
                                      std::string_view tenant_id,
                                      std::string_view engram_id,
                                      bool* exists_out = nullptr) {
    if (exists_out != nullptr) *exists_out = false;
    if (!table_exists(db, "engrams")) {
        return {};
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT COALESCE(created_at, '') FROM engrams WHERE tenant_id = ?1 AND id = ?2 LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return {};
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, engram_id);
    if (sqlite3_step(h.get()) == SQLITE_ROW) {
        if (exists_out != nullptr) *exists_out = true;
        return column_text_exact(h.get(), 0);
    }
    return {};
}

std::string random_hex_32() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    const std::uint64_t a = rng();
    const std::uint64_t b = rng();
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(a),
                  static_cast<unsigned long long>(b));
    return std::string(buf, 32);
}

void insert_presence(
    persistence::Connection& conn,
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view engram_id,
    std::string_view observed_at,
    std::string_view witness_provenance = "authoritative") {
    reject_embedded_nul(tenant_id, "tenant_id");
    reject_embedded_nul(cognizer_id, "cognizer_id");
    reject_embedded_nul(engram_id, "engram_id");
    reject_embedded_nul(witness_provenance, "witness_provenance");
    sqlite3_stmt* raw = nullptr;
    // Use a deterministic id based on (cognizer, engram) so re-runs
    // are idempotent via the synthesized PK.
    const std::string syn_id = std::string(cognizer_id) + ":" + std::string(engram_id);
    const std::string norm_ts = normalize_ts(observed_at);
    const bool has_prov_col =
        column_exists(conn.raw(), "cognizer_presence_log", "witness_provenance");
    const char* sql = has_prov_col
        ? "INSERT INTO cognizer_presence_log "
          "(id, tenant_id, cognizer_id, engram_id, observed_at, channel, witness_provenance) "
          "VALUES (?, ?, ?, ?, ?, 'default', ?) "
          "ON CONFLICT(id) DO UPDATE SET "
          "  witness_provenance = CASE "
          "    WHEN excluded.witness_provenance = 'authoritative' "
          "         AND cognizer_presence_log.witness_provenance IN ('legacy', 'statement_inferred') "
          "    THEN 'authoritative' "
          "    ELSE cognizer_presence_log.witness_provenance END, "
          "  observed_at = CASE "
          "    WHEN excluded.witness_provenance = 'authoritative' "
          "         AND cognizer_presence_log.witness_provenance IN ('legacy', 'statement_inferred') "
          "    THEN excluded.observed_at "
          "    ELSE cognizer_presence_log.observed_at END"
        : "INSERT OR IGNORE INTO cognizer_presence_log "
          "(id, tenant_id, cognizer_id, engram_id, observed_at, channel) "
          "VALUES (?, ?, ?, ?, ?, 'default')";
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(conn.raw(), "insert_presence: prepare");
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, syn_id);
    bind_sv(h.get(), 2, tenant_id);
    bind_sv(h.get(), 3, cognizer_id);
    bind_sv(h.get(), 4, engram_id);
    bind_sv(h.get(), 5, norm_ts);
    if (has_prov_col) {
        bind_sv(h.get(), 6, witness_provenance);
    }
    if (sqlite3_step(h.get()) != SQLITE_DONE) {
        throw make_sqlite_error(conn.raw(), "insert_presence: step");
    }
}

void insert_frontier_fact(
    persistence::Connection& conn,
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::optional<std::string_view> statement_id,
    std::optional<std::string_view> source_engram_id,
    std::string_view fact_kind,
    std::string_view asserted_at,
    std::string_view metadata_json) {
    reject_embedded_nul(tenant_id, "tenant_id");
    reject_embedded_nul(cognizer_id, "cognizer_id");
    if (statement_id) reject_embedded_nul(*statement_id, "statement_id");
    if (source_engram_id) reject_embedded_nul(*source_engram_id, "source_engram_id");
    // Synthesized id: cognizer + fact_kind + (statement_id or engram_id) for idempotency
    std::ostringstream id_oss;
    id_oss << cognizer_id << ":" << fact_kind << ":";
    if (statement_id) id_oss << *statement_id;
    else if (source_engram_id) id_oss << *source_engram_id;
    else id_oss << random_hex_32();
    const std::string syn_id = id_oss.str();
    const std::string norm_ts = normalize_ts(asserted_at);

    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "INSERT OR IGNORE INTO cognizer_frontier_facts "
        "(id, tenant_id, cognizer_id, statement_id, source_engram_id, "
        " fact_kind, asserted_at, metadata_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?)";
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(conn.raw(), "insert_frontier_fact: prepare");
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, syn_id);
    bind_sv(h.get(), 2, tenant_id);
    bind_sv(h.get(), 3, cognizer_id);
    if (statement_id) bind_sv(h.get(), 4, *statement_id);
    else              sqlite3_bind_null(h.get(), 4);
    if (source_engram_id) bind_sv(h.get(), 5, *source_engram_id);
    else                  sqlite3_bind_null(h.get(), 5);
    bind_sv(h.get(), 6, fact_kind);
    bind_sv(h.get(), 7, norm_ts);
    bind_sv(h.get(), 8, metadata_json);
    if (sqlite3_step(h.get()) != SQLITE_DONE) {
        throw make_sqlite_error(conn.raw(), "insert_frontier_fact: step");
    }
}

void collect_witnesses(sqlite3* db,
                       std::string_view tenant_id,
                       std::string_view cognizer_id,
                       std::string_view engram_id,
                       bool include_statements,
                       EngramWitnessResult& res) {
    if (cognizer_id.empty() || engram_id.empty()) {
        return;
    }
    const std::string engram_created_at =
        lookup_engram_created_at(db, tenant_id, engram_id, &res.engram_exists);

    if (table_exists(db, "source_unit_meta")) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT COALESCE(audience_json, '[]'), COALESCE(observed_at, '') "
                "FROM source_unit_meta WHERE tenant_id = ?1 AND engram_ref = ?2",
                -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            bind_sv(h.get(), 1, tenant_id);
            bind_sv(h.get(), 2, engram_id);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                res.saw_engram_metadata = true;
                const std::string aud = column_text_exact(h.get(), 0);
                if (json_array_contains(aud, cognizer_id)) {
                    res.authorized = true;
                    const std::string obs = column_text_exact(h.get(), 1);
                    update_earliest_ts(
                        res.earliest_witness_ts,
                        !obs.empty() ? std::string_view(obs) : std::string_view(engram_created_at));
                }
            }
        }
    }

    if (table_exists(db, "events")) {
        const bool has_holder = column_exists(db, "events", "holder_id");
        const bool has_aud = column_exists(db, "events", "audience_json");
        if (has_holder || has_aud) {
            const std::string sql = std::string("SELECT ") +
                (has_holder ? "COALESCE(holder_id, '')" : "''") + ", " +
                (has_aud ? "COALESCE(audience_json, '')" : "''") +
                " FROM events WHERE tenant_id = ?1 AND engram_ref = ?2";
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) == SQLITE_OK) {
                StmtHandle h(raw);
                bind_sv(h.get(), 1, tenant_id);
                bind_sv(h.get(), 2, engram_id);
                while (sqlite3_step(h.get()) == SQLITE_ROW) {
                    res.saw_engram_metadata = true;
                    const std::string holder = column_text_exact(h.get(), 0);
                    const std::string aud = column_text_exact(h.get(), 1);
                    bool non_empty_aud = false;
                    const bool in_aud = json_array_contains(aud, cognizer_id, &non_empty_aud);
                    if (in_aud || (!non_empty_aud && holder == cognizer_id)) {
                        res.authorized = true;
                        update_earliest_ts(res.earliest_witness_ts, engram_created_at);
                    }
                }
            }
        }
    }

    if (table_exists(db, "source_documents")) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT COALESCE(holder_id, ''), COALESCE(registered_at, '') "
                "FROM source_documents WHERE tenant_id = ?1 AND engram_ref = ?2",
                -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            bind_sv(h.get(), 1, tenant_id);
            bind_sv(h.get(), 2, engram_id);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                res.saw_engram_metadata = true;
                if (column_text_exact(h.get(), 0) == cognizer_id) {
                    res.authorized = true;
                    const std::string reg = column_text_exact(h.get(), 1);
                    update_earliest_ts(
                        res.earliest_witness_ts,
                        !reg.empty() ? std::string_view(reg) : std::string_view(engram_created_at));
                }
            }
        }
    }

    {
        const bool has_presence_prov =
            table_exists(db, "cognizer_presence_log") &&
            column_exists(db, "cognizer_presence_log", "witness_provenance");
        const char* presence_sql = has_presence_prov
            ? "SELECT cognizer_id, COALESCE(observed_at, '') FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND engram_id = ?2 "
              "  AND witness_provenance NOT IN ('legacy', 'statement_inferred')"
            : "SELECT cognizer_id, COALESCE(observed_at, '') FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND engram_id = ?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, presence_sql, -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            bind_sv(h.get(), 1, tenant_id);
            bind_sv(h.get(), 2, engram_id);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                res.saw_engram_metadata = true;
                if (column_text_exact(h.get(), 0) == cognizer_id) {
                    res.authorized = true;
                    update_earliest_ts(res.earliest_witness_ts, column_text_exact(h.get(), 1));
                }
            }
        }
    }

    if (include_statements && table_exists(db, "statements")) {
        std::string escaped;
        escaped.reserve(engram_id.size());
        for (const char ch : engram_id) {
            if (ch == '\\' || ch == '%' || ch == '_') escaped.push_back('\\');
            escaped.push_back(ch);
        }
        const std::string like_pattern = "%" + escaped + "%";
        const bool has_stmt_auth = column_exists(db, "statements", "audience_authoritative");
        const std::string stmt_sql = has_stmt_auth
            ? "SELECT COALESCE(holder_id, ''), COALESCE(evidence_json, '[]'), "
              "       COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       COALESCE(audience_authoritative, 0) "
              "FROM statements "
              "WHERE tenant_id = ?1 AND evidence_json LIKE ?2 ESCAPE '\\' "
              "  AND consolidation_state <> 'forgotten' "
              "  AND review_status NOT IN ('rejected', 'pending_review')"
            : "SELECT COALESCE(holder_id, ''), COALESCE(evidence_json, '[]'), "
              "       COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       0 "
              "FROM statements "
              "WHERE tenant_id = ?1 AND evidence_json LIKE ?2 ESCAPE '\\' "
              "  AND consolidation_state <> 'forgotten' "
              "  AND review_status NOT IN ('rejected', 'pending_review')";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, stmt_sql.c_str(), -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            bind_sv(h.get(), 1, tenant_id);
            bind_sv(h.get(), 2, like_pattern);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                const std::string holder = column_text_exact(h.get(), 0);
                const std::string ev = column_text_exact(h.get(), 1);
                const std::string pb = column_text_exact(h.get(), 2);
                const std::string ts = column_text_exact(h.get(), 3);
                const bool aud_auth = sqlite3_column_int(h.get(), 4) != 0;
                if (!evidence_mentions_engram(ev, engram_id)) {
                    continue;
                }
                res.saw_engram_metadata = true;
                bool non_empty_pb = false;
                const bool in_pb = json_array_contains(pb, cognizer_id, &non_empty_pb);
                if (aud_auth) {
                    if (in_pb || (!non_empty_pb && holder == cognizer_id)) {
                        res.authorized = true;
                        update_earliest_ts(res.earliest_witness_ts, ts);
                    }
                } else {
                    if (holder == cognizer_id && (!non_empty_pb || in_pb)) {
                        res.authorized = true;
                        update_earliest_ts(res.earliest_witness_ts, ts);
                    }
                }
            }
        }
    }
}

}  // namespace

NonStatementWitness check_non_statement_witness(sqlite3* db,
                                                std::string_view tenant_id,
                                                std::string_view cognizer_id,
                                                std::string_view engram_id) {
    EngramWitnessResult full;
    collect_witnesses(db, tenant_id, cognizer_id, engram_id,
                      /*include_statements=*/false, full);
    return NonStatementWitness{
        .saw_metadata = full.saw_engram_metadata || full.engram_exists,
        .has_witness_metadata = full.saw_engram_metadata,
        .authorized = full.authorized,
        .earliest_witness_ts = std::move(full.earliest_witness_ts),
    };
}

EngramWitnessResult evaluate_engram_witness(sqlite3* db,
                                            std::string_view tenant_id,
                                            std::string_view cognizer_id,
                                            std::string_view engram_id) {
    EngramWitnessResult res;
    collect_witnesses(db, tenant_id, cognizer_id, engram_id,
                      /*include_statements=*/true, res);
    return res;
}

ExplicitToldWitnessResult evaluate_explicit_told_grant(sqlite3* db,
                                                       std::string_view tenant_id,
                                                       std::string_view cognizer_id,
                                                       std::string_view statement_id,
                                                       std::string_view engram_id) {
    ExplicitToldWitnessResult out;
    if (cognizer_id.empty() || engram_id.empty()) {
        return out;
    }
    const NonStatementWitness nw = check_non_statement_witness(db, tenant_id, cognizer_id, engram_id);
    if (nw.authorized) {
        out.authorized = true;
        out.earliest_witness_ts = nw.earliest_witness_ts;
        return out;
    }

    if (!statement_id.empty() && table_exists(db, "statements")) {
        const bool has_stmt_auth = column_exists(db, "statements", "audience_authoritative");
        const char* sql = has_stmt_auth
            ? "SELECT COALESCE(holder_id, ''), COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       consolidation_state, review_status, COALESCE(audience_authoritative, 0) "
              "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1"
            : "SELECT COALESCE(holder_id, ''), COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       consolidation_state, review_status, 0 "
              "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            bind_sv(h.get(), 1, statement_id);
            bind_sv(h.get(), 2, tenant_id);
            if (sqlite3_step(h.get()) == SQLITE_ROW) {
                const std::string holder = column_text_exact(h.get(), 0);
                const std::string pb = column_text_exact(h.get(), 1);
                const std::string ts = column_text_exact(h.get(), 2);
                const std::string state = column_text_exact(h.get(), 3);
                const std::string review = column_text_exact(h.get(), 4);
                const bool aud_auth = sqlite3_column_int(h.get(), 5) != 0;
                if (state == "forgotten" || review == "rejected" || review == "pending_review") {
                    return out;
                }
                bool non_empty_pb = false;
                const bool in_pb = json_array_contains(pb, cognizer_id, &non_empty_pb);
                if (aud_auth) {
                    if (in_pb || (!non_empty_pb && holder == cognizer_id)) {
                        out.authorized = true;
                        if (!ts.empty()) out.earliest_witness_ts = ts;
                    }
                    return out;
                }
                if (nw.has_witness_metadata) {
                    return out;
                }
                if (holder == cognizer_id && (!non_empty_pb || in_pb)) {
                    out.authorized = true;
                    if (!ts.empty()) out.earliest_witness_ts = ts;
                }
                return out;
            }
        }
    }

    if (!nw.has_witness_metadata) {
        out.authorized = true;
    }
    return out;
}

KnowledgeFrontier::KnowledgeFrontier(persistence::SqliteAdapter& adapter)
    : adapter_(adapter) {}

void KnowledgeFrontier::record_presence_from_statement(
    std::string_view tenant_id,
    const std::vector<std::string>& perceived_by,
    std::string_view engram_id,
    std::string_view observed_at,
    persistence::Connection& conn,
    std::string_view witness_provenance) {
    for (const auto& cog : perceived_by) {
        insert_presence(conn, tenant_id, cog, engram_id, observed_at, witness_provenance);
    }
}

void KnowledgeFrontier::record_explicit_told(
    std::string_view tenant_id,
    const std::vector<std::string>& perceived_by,
    std::string_view statement_id,
    std::string_view source_engram_id,
    std::string_view observed_at,
    persistence::Connection& conn) {
    for (const auto& cog : perceived_by) {
        insert_frontier_fact(conn, tenant_id, cog,
            statement_id, source_engram_id, "explicit_told",
            observed_at, "{}");
    }
}

void KnowledgeFrontier::record_accessible_source(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view adapter_name,
    std::string_view source_engram_id,
    std::string_view observed_at,
    persistence::Connection& conn) {
    std::string metadata = std::string("{\"adapter_name\":\"")
        + std::string(adapter_name) + "\"}";
    insert_frontier_fact(conn, tenant_id, cognizer_id,
        std::nullopt, source_engram_id, "accessible_source",
        observed_at, metadata);
}

void KnowledgeFrontier::record_group_membership(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view group_id,
    std::string_view at_iso8601,
    persistence::Connection& conn) {
    // 迁移 0037 起：写入带时间维度的 cognizer_group_membership 表（幂等）。
    // 旧路径写 cognizer_frontier_facts.fact_kind='membership' 但 source_engram_id=NULL
    // 导致永不进 visible_engrams_at 的五路并集——已废弃。
    reject_embedded_nul(tenant_id, "tenant_id");
    reject_embedded_nul(cognizer_id, "cognizer_id");
    reject_embedded_nul(group_id, "group_id");
    reject_embedded_nul(at_iso8601, "at_iso8601");
    const std::string norm_ts = normalize_ts(at_iso8601);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO cognizer_group_membership "
        "  (tenant_id, group_id, cognizer_id, joined_at, left_at, recorded_at) "
        "VALUES (?1, ?2, ?3, ?4, NULL, datetime('now')) "
        "ON CONFLICT (tenant_id, group_id, cognizer_id, joined_at) DO NOTHING";
    sqlite3_prepare_v2(conn.raw(), sql, -1, &stmt, nullptr);
    StmtHandle h(stmt);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, group_id);
    bind_sv(h.get(), 3, cognizer_id);
    bind_sv(h.get(), 4, norm_ts);
    if (sqlite3_step(h.get()) != SQLITE_DONE) {
        throw std::runtime_error(std::string("record_group_membership INSERT: ") + sqlite3_errmsg(conn.raw()));
    }
}

std::unordered_set<std::string> KnowledgeFrontier::get_group_members_at(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view as_of_iso8601) const {
    // as-of 时间切面查询：成员关系在 joined_at <= as_of < left_at
    // （left_at=NULL 视为 +∞）时有效。
    if (has_embedded_nul(tenant_id) || has_embedded_nul(cognizer_id) || has_embedded_nul(as_of_iso8601)) {
        return {};
    }
    const std::string norm_as_of = normalize_ts(as_of_iso8601);
    std::unordered_set<std::string> groups;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT group_id FROM cognizer_group_membership "
        " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
        "   AND starling_ts_key(joined_at) <= starling_ts_key(?3) "
        "   AND (left_at IS NULL OR starling_ts_key(left_at) > starling_ts_key(?3))";
    sqlite3_prepare_v2(adapter_.connection().raw(), sql, -1, &stmt, nullptr);
    StmtHandle h(stmt);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, cognizer_id);
    bind_sv(h.get(), 3, norm_as_of);
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        std::string g = column_text_exact(h.get(), 0);
        if (!g.empty()) {
            groups.emplace(std::move(g));
        }
    }
    return groups;
}

std::unordered_set<std::string> KnowledgeFrontier::group_members_at(
    std::string_view tenant_id,
    std::string_view group_id,
    std::string_view as_of_iso8601) const {
    // 反向 as-of：某组在给定时刻的成员（写入时展开 group:* 用）。
    if (has_embedded_nul(tenant_id) || has_embedded_nul(group_id) || has_embedded_nul(as_of_iso8601)) {
        return {};
    }
    const std::string norm_as_of = normalize_ts(as_of_iso8601);
    std::unordered_set<std::string> members;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT cognizer_id FROM cognizer_group_membership "
        " WHERE tenant_id = ?1 AND group_id = ?2 "
        "   AND starling_ts_key(joined_at) <= starling_ts_key(?3) "
        "   AND (left_at IS NULL OR starling_ts_key(left_at) > starling_ts_key(?3))";
    sqlite3_prepare_v2(adapter_.connection().raw(), sql, -1, &stmt, nullptr);
    StmtHandle h(stmt);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, group_id);
    bind_sv(h.get(), 3, norm_as_of);
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        std::string m = column_text_exact(h.get(), 0);
        if (!m.empty()) {
            members.emplace(std::move(m));
        }
    }
    return members;
}

void KnowledgeFrontier::record_explicit_negation(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view referenced_statement_id,
    std::string_view source_engram_id,
    std::string_view observed_at,
    persistence::Connection& conn) {
    insert_frontier_fact(conn, tenant_id, cognizer_id,
        referenced_statement_id, source_engram_id, "explicit_not_told",
        observed_at, "{}");
}

std::unordered_set<std::string> KnowledgeFrontier::visible_engrams_at(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view as_of_iso8601) const {
    // Spec §6.5: 五路并集 - explicit_not_told 减集
    //   visible = presence_log ∪ explicit_told ∪ accessible_source ∪ membership
    //             − explicit_not_told
    if (cognizer_id.starts_with("__system_tenant__:") ||
        has_embedded_nul(tenant_id) ||
        has_embedded_nul(cognizer_id) ||
        has_embedded_nul(as_of_iso8601)) {
        return {};
    }
    const std::string norm_as_of = normalize_ts(as_of_iso8601);
    auto& conn = adapter_.connection();
    sqlite3* db = conn.raw();
    std::unordered_set<std::string> out;

    const bool has_presence_prov = column_exists(db, "cognizer_presence_log", "witness_provenance");
    {
        sqlite3_stmt* raw = nullptr;
        const char* sql = has_presence_prov
            ? "SELECT engram_id, COALESCE(witness_provenance, 'authoritative') "
              "FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND cognizer_id = ?2 "
              "  AND starling_ts_key(observed_at) <= starling_ts_key(?3) "
              "  AND COALESCE(witness_provenance, 'authoritative') <> 'statement_inferred'"
            : "SELECT engram_id, 'authoritative' FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND cognizer_id = ?2 "
              "  AND starling_ts_key(observed_at) <= starling_ts_key(?3)";
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "visible_engrams_at: prepare presence");
        }
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, cognizer_id);
        bind_sv(h.get(), 3, norm_as_of);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            if (sqlite3_column_type(h.get(), 0) == SQLITE_NULL) continue;
            const std::string eng_id = column_text_exact(h.get(), 0);
            const std::string prov = column_text_exact(h.get(), 1);
            if (prov != "legacy") {
                out.insert(eng_id);
                continue;
            }
            const EngramWitnessResult w = evaluate_engram_witness(db, tenant_id, cognizer_id, eng_id);
            if (w.authorized) {
                if (!w.earliest_witness_ts.has_value() || w.earliest_witness_ts->empty() ||
                    persistence::try_compare_timestamps(*w.earliest_witness_ts, norm_as_of).value_or(1) <= 0) {
                    out.insert(eng_id);
                }
            } else if (!w.saw_engram_metadata && !w.engram_exists) {
                out.insert(eng_id);
            }
        }
    }

    {
        sqlite3_stmt* raw = nullptr;
        const char* sql =
            "SELECT source_engram_id, fact_kind, COALESCE(statement_id, '') FROM cognizer_frontier_facts "
            " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
            "   AND fact_kind IN ('explicit_told','accessible_source','membership') "
            "   AND starling_ts_key(asserted_at) <= starling_ts_key(?3) "
            "   AND source_engram_id IS NOT NULL";
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "visible_engrams_at: prepare frontier_facts");
        }
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, cognizer_id);
        bind_sv(h.get(), 3, norm_as_of);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            if (sqlite3_column_type(h.get(), 0) == SQLITE_NULL) continue;
            const std::string eng_id = column_text_exact(h.get(), 0);
            const std::string kind = column_text_exact(h.get(), 1);
            const std::string stmt_id = column_text_exact(h.get(), 2);
            if (out.contains(eng_id)) continue;
            if (kind == "membership") {
                out.insert(eng_id);
                continue;
            }
            if (kind == "explicit_told") {
                const ExplicitToldWitnessResult w = evaluate_explicit_told_grant(
                    db, tenant_id, cognizer_id, stmt_id, eng_id);
                if (w.authorized) {
                    if (!w.earliest_witness_ts.has_value() || w.earliest_witness_ts->empty() ||
                        persistence::try_compare_timestamps(*w.earliest_witness_ts, norm_as_of).value_or(1) <= 0) {
                        out.insert(eng_id);
                    }
                }
                continue;
            }
            const EngramWitnessResult w = evaluate_engram_witness(db, tenant_id, cognizer_id, eng_id);
            if (w.authorized) {
                if (!w.earliest_witness_ts.has_value() || w.earliest_witness_ts->empty() ||
                    persistence::try_compare_timestamps(*w.earliest_witness_ts, norm_as_of).value_or(1) <= 0) {
                    out.insert(eng_id);
                }
            } else if (!w.saw_engram_metadata && !w.engram_exists) {
                out.insert(eng_id);
            }
        }
    }

    {
        sqlite3_stmt* raw = nullptr;
        const char* sql =
            "SELECT source_engram_id FROM cognizer_frontier_facts "
            " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
            "   AND fact_kind = 'explicit_not_told' "
            "   AND starling_ts_key(asserted_at) <= starling_ts_key(?3) "
            "   AND source_engram_id IS NOT NULL";
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "visible_engrams_at: prepare not_told");
        }
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, cognizer_id);
        bind_sv(h.get(), 3, norm_as_of);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            if (sqlite3_column_type(h.get(), 0) != SQLITE_NULL) {
                out.erase(column_text_exact(h.get(), 0));
            }
        }
    }
    return out;
}

}  // namespace starling::cognizer
