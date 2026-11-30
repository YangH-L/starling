#include "starling/cognizer/knowledge_frontier.hpp"

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"

#include <sqlite3.h>

#include <optional>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>

namespace starling::cognizer {

namespace {


void bind_sv(sqlite3_stmt* statement, int index, std::string_view value) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw starling::persistence::SqliteError("knowledge frontier: text too large", SQLITE_TOOBIG);
    }
    const int bind_result = sqlite3_bind_text(statement, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
    if (bind_result != SQLITE_OK) {
        throw starling::persistence::SqliteError(std::string("knowledge frontier: text bind: ") + sqlite3_errstr(bind_result), bind_result);
    }
}
void bind_null(sqlite3_stmt* statement, int index) {
    if (sqlite3_bind_null(statement, index) != SQLITE_OK) {
        throw starling::persistence::detail::make_sqlite_error(sqlite3_db_handle(statement), "frontier null bind");
    }
}
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;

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
    std::string_view observed_at) {
    sqlite3_stmt* raw = nullptr;
    // Use a deterministic id based on (cognizer, engram) so re-runs
    // are idempotent via INSERT OR IGNORE on the synthesized PK.
    const std::string syn_id = std::string(cognizer_id) + ":" + std::string(engram_id);
    const char* sql =
        "INSERT OR IGNORE INTO cognizer_presence_log "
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
    bind_sv(h.get(), 5, observed_at);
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
    // Synthesized id: cognizer + fact_kind + (statement_id or engram_id) for idempotency
    std::ostringstream id_oss;
    id_oss << cognizer_id << ":" << fact_kind << ":";
    const bool has_stmt = statement_id && !statement_id->empty();
    const bool has_eng = source_engram_id && !source_engram_id->empty();
    if (has_stmt && has_eng) {
        id_oss << *statement_id << ":" << *source_engram_id;
    } else if (has_stmt) {
        id_oss << *statement_id;
    } else if (has_eng) {
        id_oss << *source_engram_id;
    } else {
        id_oss << random_hex_32();
    }
    const std::string syn_id = id_oss.str();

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
    if (statement_id) {
        bind_sv(h.get(), 4, *statement_id);
    } else {
        bind_null(h.get(), 4);
    }
    if (source_engram_id) {
        bind_sv(h.get(), 5, *source_engram_id);
    } else {
        bind_null(h.get(), 5);
    }
    bind_sv(h.get(), 6, fact_kind);
    bind_sv(h.get(), 7, asserted_at);
    bind_sv(h.get(), 8, metadata_json);
    if (sqlite3_step(h.get()) != SQLITE_DONE) {
        throw make_sqlite_error(conn.raw(), "insert_frontier_fact: step");
    }
}

}  // namespace

KnowledgeFrontier::KnowledgeFrontier(persistence::SqliteAdapter& adapter)
    : adapter_(adapter) {}

void KnowledgeFrontier::record_presence_from_statement(
    std::string_view tenant_id,
    const std::vector<std::string>& perceived_by,
    std::string_view engram_id,
    std::string_view observed_at,
    persistence::Connection& conn) {
    for (const auto& cog : perceived_by) {
        insert_presence(conn, tenant_id, cog, engram_id, observed_at);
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
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO cognizer_group_membership "
        "  (tenant_id, group_id, cognizer_id, joined_at, left_at, recorded_at) "
        "VALUES (?1, ?2, ?3, ?4, NULL, datetime('now')) "
        "ON CONFLICT (tenant_id, group_id, cognizer_id, joined_at) DO NOTHING";
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(conn.raw(), "record_group_membership prepare");
    }
    StmtHandle handle(stmt);
    bind_sv(stmt, 1, tenant_id);
    bind_sv(stmt, 2, group_id);
    bind_sv(stmt, 3, cognizer_id);
    bind_sv(stmt, 4, at_iso8601);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::string msg = sqlite3_errmsg(conn.raw());
        throw std::runtime_error("record_group_membership INSERT: " + msg);
    }
}

std::unordered_set<std::string> KnowledgeFrontier::get_group_members_at(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view as_of_iso8601) const {
    // as-of 时间切面查询：成员关系在 joined_at <= as_of < left_at
    // （left_at=NULL 视为 +∞）时有效。
    std::unordered_set<std::string> groups;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT group_id FROM cognizer_group_membership "
        " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
        "   AND joined_at <= ?3 "
        "   AND (left_at IS NULL OR left_at > ?3)";
    auto* database = adapter_.connection().raw();
    if (sqlite3_prepare_v2(database, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(database, "group membership query prepare");
    }
    StmtHandle handle(stmt);
    bind_sv(stmt, 1, tenant_id);
    bind_sv(stmt, 2, cognizer_id);
    bind_sv(stmt, 3, as_of_iso8601);
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(stmt)) == SQLITE_ROW) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        groups.emplace(text);
    }
    if (step_result != SQLITE_DONE) { throw make_sqlite_error(database, "group membership step"); }
    return groups;
}

std::unordered_set<std::string> KnowledgeFrontier::group_members_at(
    std::string_view tenant_id,
    std::string_view group_id,
    std::string_view as_of_iso8601) const {
    // 反向 as-of：某组在给定时刻的成员（写入时展开 group:* 用）。
    std::unordered_set<std::string> members;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT cognizer_id FROM cognizer_group_membership "
        " WHERE tenant_id = ?1 AND group_id = ?2 "
        "   AND joined_at <= ?3 "
        "   AND (left_at IS NULL OR left_at > ?3)";
    auto* database = adapter_.connection().raw();
    if (sqlite3_prepare_v2(database, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(database, "group membership query prepare");
    }
    StmtHandle handle(stmt);
    bind_sv(stmt, 1, tenant_id);
    bind_sv(stmt, 2, group_id);
    bind_sv(stmt, 3, as_of_iso8601);
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(stmt)) == SQLITE_ROW) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        members.emplace(text);
    }
    if (step_result != SQLITE_DONE) { throw make_sqlite_error(database, "group membership step"); }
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
    auto& conn = adapter_.connection();
    sqlite3* db = conn.raw();
    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "SELECT engram_id FROM cognizer_presence_log "
        " WHERE tenant_id = ?1 AND cognizer_id = ?2 AND observed_at <= ?3 "
        "   AND COALESCE(channel, '') != 'occluded' "
        "UNION "
        "SELECT source_engram_id FROM cognizer_frontier_facts "
        " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
        "   AND fact_kind IN ('explicit_told','accessible_source','membership') "
        "   AND asserted_at <= ?3 "
        "   AND source_engram_id IS NOT NULL "
        "EXCEPT "
        "SELECT source_engram_id FROM cognizer_frontier_facts "
        " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
        "   AND fact_kind = 'explicit_not_told' "
        "   AND asserted_at <= ?3 "
        "   AND source_engram_id IS NOT NULL";
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(db, "visible_engrams_at: prepare");
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, cognizer_id);
    bind_sv(h.get(), 3, as_of_iso8601);

    std::unordered_set<std::string> out;
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(h.get())) == SQLITE_ROW) {
        if (sqlite3_column_type(h.get(), 0) != SQLITE_NULL) {
            out.insert(reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 0)));
        }
    }
    if (step_result != SQLITE_DONE) { throw make_sqlite_error(db, "visible_engrams_at step"); }
    return out;
}

}  // namespace starling::cognizer
