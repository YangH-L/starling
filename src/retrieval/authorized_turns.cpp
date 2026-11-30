#include "starling/retrieval/retrieval_planner.hpp"
#include "starling/security/reader_policy.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/extractor/claim_contract.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <span>
#include <map>
#include <set>
#include <sstream>
namespace starling::retrieval {
namespace {
std::string col(sqlite3_stmt* statement, int column_index) {
    const auto* bytes = sqlite3_column_text(statement, column_index);
    if (bytes == nullptr) {
        return {};
    }
    const std::span text_bytes(
        bytes, static_cast<std::size_t>(sqlite3_column_bytes(statement, column_index)));
    return {text_bytes.begin(), text_bytes.end()};
}
std::string lower(std::string value) {
    for (auto& character : value) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + 32);
        }
    }
    return value;
}
std::vector<SourceEntryOut> load(persistence::SqliteAdapter& adapter, const PlannerQuery& query,
                                 std::string_view search, std::string_view session = {},
                                 std::int64_t turn = 0, int radius = 0,
                                 std::string_view scope = {}) {
    auto audience = query.audience_parties;
    audience.push_back(query.querier);
    if (!query.perspective.empty()) {
        audience.push_back(query.perspective);
    }
    security::ReaderPolicy policy(adapter, query.tenant_id, audience, query.as_of_iso8601);
    const char* sql =
        "SELECT "
        "m.engram_ref,m.clause_id,m.speaker,m.session_id,m.observed_at,m.provenance,e.payload_"
        "inline,m.audience_json FROM source_unit_meta m JOIN engrams e ON e.tenant_id=m.tenant_id "
        "AND e.id=m.engram_ref WHERE m.tenant_id=?1 AND m.observed_at IS NOT NULL AND "
        "m.observed_at<=?2 AND e.created_at<=?2 AND e.erased_at IS NULL AND "
        "e.retention_mode='audit_retain' AND (COALESCE(?3,'')='' OR (m.session_id=?3 AND "
        "m.turn_index BETWEEN ?4 AND ?5)) ORDER BY "
        "m.observed_at,m.session_id,m.turn_index,m.clause_id,m.engram_ref";
    persistence::Stmt stmt(adapter.connection().raw(), sql);
    stmt.bind(query.tenant_id, query.as_of_iso8601, session, turn - radius, turn + radius);
    std::vector<SourceEntryOut> out;
    std::map<std::string, nlohmann::json> parsed;
    std::vector<std::string> terms;
    std::istringstream words{lower(std::string(search))};
    std::string word;
    while (words >> word) {
        terms.push_back(word);
    }
    while (stmt.step_row()) {
        SourceEntryOut entry;
        entry.engram_ref = col(stmt.raw(), 0);
        if (!policy.engram(entry.engram_ref)) {
            continue;
        }
        const auto unit_readers = nlohmann::json::parse(col(stmt.raw(), 7), nullptr, false);
        if (!unit_readers.is_array()) {
            continue;
        }
        try {
            if (!security::covers(unit_readers.get<security::Readers>(), audience)) {
                continue;
            }
        } catch (const nlohmann::json::exception&) {
            continue;
        }
        if (!scope.empty() && col(stmt.raw(), 7) != scope) {
            continue;  // fixed source audience domain
        }
        entry.clause_id = col(stmt.raw(), 1);
        entry.speaker = col(stmt.raw(), 2);
        entry.session_id = col(stmt.raw(), 3);
        entry.observed_at = col(stmt.raw(), 4);
        entry.provenance = col(stmt.raw(), 5);
        auto [it, inserted] = parsed.try_emplace(entry.engram_ref);
        if (inserted) {
            it->second = nlohmann::json::parse(extractor::claim_source_units(col(stmt.raw(), 6)),
                                               nullptr, false);
        }
        if (!it->second.is_array()) {
            continue;
        }
        for (const auto& unit : it->second) {
            if (unit.value("clause_id", std::string()) == entry.clause_id) {
                entry.text = unit.value("utterance", std::string());
                if (entry.text.empty()) {
                    entry.text = unit.value("text", std::string());
                }
                break;
            }
        }
        if (entry.text.empty()) {
            continue;
        }
        const auto text = lower(entry.text);
        for (const auto& term : terms) {
            if (text.find(term) != std::string::npos) {
                entry.score += 1;
            }
        }
        if (!terms.empty() && entry.score == 0) {
            continue;
        }
        out.push_back(std::move(entry));
    }
    return out;
}
}  // namespace
std::vector<SourceEntryOut> RetrievalPlanner::search_authorized_turns(const PlannerQuery& query,
                                                                      std::string_view text,
                                                                      std::size_t limit) {
    if (limit > 200) {
        throw std::invalid_argument("raw search limit exceeds 200");
    }
    if (text.empty() || limit == 0) {
        return {};
    }
    auto out = load(adapter_, query, text);
    std::stable_sort(out.begin(), out.end(),
                     [](const auto& left, const auto& right) { return left.score > right.score; });
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}
std::vector<SourceEntryOut> RetrievalPlanner::expand_turn_window(const PlannerQuery& query,
                                                                 std::string_view engram,
                                                                 std::string_view clause,
                                                                 int radius) {
    if (radius < 0 || radius > 20) {
        throw std::invalid_argument("raw window radius must be 0..20");
    }
    auto audience = query.audience_parties;
    audience.push_back(query.querier);
    if (!query.perspective.empty()) {
        audience.push_back(query.perspective);
    }
    security::ReaderPolicy policy(adapter_, query.tenant_id, audience, query.as_of_iso8601);
    if (!policy.engram(std::string(engram))) {
        return {};
    }
    persistence::Stmt anchor(
        adapter_.connection().raw(),
        "SELECT session_id,turn_index,audience_json FROM source_unit_meta WHERE tenant_id=? AND "
        "engram_ref=? AND clause_id=? AND observed_at<=?");
    anchor.bind(query.tenant_id, engram, clause, query.as_of_iso8601);
    if (!anchor.step_row() || sqlite3_column_type(anchor.raw(), 1) == SQLITE_NULL) {
        return {};
    }
    auto out = load(adapter_, query, "", col(anchor.raw(), 0),
                    sqlite3_column_int64(anchor.raw(), 1), radius, col(anchor.raw(), 2));
    if (out.size() > 200) {
        out.resize(200);
    }
    return out;
}
std::vector<SourceEntryOut> RetrievalPlanner::trace_entity_timeline(const PlannerQuery& query,
                                                                    std::string_view entity,
                                                                    std::size_t limit) {
    if (limit > 200) {
        throw std::invalid_argument("timeline limit exceeds 200");
    }
    if (entity.empty() || limit == 0) {
        return {};
    }
    auto out = load(adapter_, query, entity);
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}
RawFollowup RetrievalPlanner::followup_raw(const PlannerQuery& query, std::string_view text,
                                           std::string_view engram, std::string_view clause,
                                           std::size_t limit) {
    RawFollowup result;
    result.turns = search_authorized_turns(query, text, limit);
    result.steps = 1;
    if (engram.empty() && !result.turns.empty()) {
        engram = result.turns.front().engram_ref;
        clause = result.turns.front().clause_id;
    }
    // Own the anchor before merging (string_views may point into result.turns).
    const std::string anchor(engram);
    const std::string unit(clause);
    if (!anchor.empty()) {
        auto window = expand_turn_window(query, anchor, unit, 2);
        ++result.steps;
        std::set<std::pair<std::string, std::string>> ids;
        for (const auto& turn : result.turns) {
            ids.emplace(turn.engram_ref, turn.clause_id);
        }
        for (auto& turn : window) {
            if (result.turns.size() < limit &&
                ids.emplace(turn.engram_ref, turn.clause_id).second) {
                result.turns.push_back(std::move(turn));
            }
        }
    }
    return result;
}
}  // namespace starling::retrieval
