#include "starling/security/reader_policy.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/stmt.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <span>
#include <ctime>
#include <stdexcept>
namespace starling::security {
using persistence::Stmt;
using Json = nlohmann::json;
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
bool interval(const std::string& from, const std::string& valid_to, const std::string& as_of) {
    return (from.empty() || from <= as_of) && (valid_to.empty() || as_of < valid_to);
}
}  // namespace
Readers canonical(Readers readers) {
    if (std::any_of(readers.begin(), readers.end(),
                    [](const auto& reader) { return reader.empty() || reader == "*"; })) {
        throw std::invalid_argument("IFC requires explicit reader identities");
    }
    std::sort(readers.begin(), readers.end());
    readers.erase(std::unique(readers.begin(), readers.end()), readers.end());
    return readers;
}
bool covers(const Readers& readers, const Readers& audience) {
    const auto normalized_readers = canonical(readers);
    const auto normalized_audience = canonical(audience);
    return !normalized_audience.empty() &&
           std::includes(normalized_readers.begin(), normalized_readers.end(),
                         normalized_audience.begin(), normalized_audience.end());
}
std::string utc_now() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc_time{};
#ifdef _WIN32
    gmtime_s(&utc_time, &now);
#else
    gmtime_r(&now, &utc_time);
#endif
    std::array<char, 32> formatted{};
    const auto length =
        std::strftime(formatted.data(), formatted.size(), "%Y-%m-%dT%H:%M:%SZ", &utc_time);
    return {formatted.data(), length};
}
ReaderPolicy::ReaderPolicy(persistence::SqliteAdapter& adapter, std::string tenant,
                           Readers audience, std::string as_of)
    : ReaderPolicy(adapter.connection(), std::move(tenant), std::move(audience), std::move(as_of)) {
}
ReaderPolicy::ReaderPolicy(persistence::Connection& conn, std::string tenant, Readers audience,
                           std::string as_of)
    : conn_(conn),
      tenant_(std::move(tenant)),
      as_of_(std::move(as_of)),
      audience_(canonical(std::move(audience))) {
    if (tenant_.empty() || as_of_.empty() || audience_.empty()) {
        throw std::invalid_argument("IFC missing tenant/audience/as_of");
    }
    bool first = true;
    for (const auto& party : audience_) {
        std::unordered_set<std::string> party_frontier;
        Stmt frontier(
            conn_.get().raw(),
            "SELECT engram_id FROM cognizer_presence_log WHERE tenant_id=?1 AND cognizer_id=?2 AND "
            "observed_at<=?3 AND COALESCE(channel,'')!='occluded' UNION SELECT source_engram_id "
            "FROM cognizer_frontier_facts WHERE tenant_id=?1 AND cognizer_id=?2 AND "
            "asserted_at<=?3 AND fact_kind IN ('explicit_told','accessible_source','membership') "
            "AND source_engram_id IS NOT NULL EXCEPT SELECT source_engram_id FROM "
            "cognizer_frontier_facts WHERE tenant_id=?1 AND cognizer_id=?2 AND asserted_at<=?3 AND "
            "fact_kind='explicit_not_told' AND source_engram_id IS NOT NULL");
        frontier.bind(tenant_, party, as_of_);
        while (frontier.step_row()) {
            party_frontier.insert(col(frontier.raw(), 0));
        }
        if (first) {
            visible_ = std::move(party_frontier);
            first = false;
        } else {
            std::erase_if(visible_, [&](const auto& engram_id) {
                return !party_frontier.contains(engram_id);
            });
        }
    }
    // Even a stale presence entry cannot resurrect erased, future or unretained text.
    std::erase_if(visible_, [&](const auto& engram_id) { return !engram(engram_id); });
}
bool ReaderPolicy::engram(const std::string& engram_id) const {
    if (!visible_.contains(engram_id)) {
        return false;
    }
    Stmt statement(conn_.get().raw(),
                   "SELECT created_at FROM engrams WHERE tenant_id=? AND id=? AND erased_at IS "
                   "NULL AND retention_mode='audit_retain'");
    statement.bind(tenant_, engram_id);
    if (!statement.step_row() || col(statement.raw(), 0) > as_of_) {
        return false;
    }
    Stmt light(conn_.get().raw(),
               "SELECT readers_json,valid_time,channel_kind FROM engram_ifc_labels WHERE "
               "tenant_id=? AND engram_ref=?");
    light.bind(tenant_, engram_id);
    if (light.step_row()) {
        if (col(light.raw(), 2) == "occluded") {
            return false;
        }
        auto parsed = Json::parse(col(light.raw(), 0), nullptr, false);
        if (!parsed.is_array() || col(light.raw(), 1) > as_of_) {
            return false;
        }
        try {
            if (!covers(parsed.get<Readers>(), audience_)) {
                return false;
            }
        } catch (const Json::exception&) {
            return false;
        }
    }
    return true;
}
bool ReaderPolicy::visit(const std::string& statement_id, std::unordered_set<std::string>& path,
                         std::size_t& fuel, bool historical, bool bound_observed_at) const {
    if (fuel == 0 || path.size() >= 128 || !path.insert(statement_id).second) {
        return false;
    }
    --fuel;
    Stmt statement_query(
        conn_.get().raw(),
        "SELECT "
        "evidence_json,derived_from_json,valid_from,valid_to,observed_at,consolidation_state,"
        "review_status FROM statements WHERE tenant_id=? AND id=?");
    statement_query.bind(tenant_, statement_id);
    if (!statement_query.step_row()) {
        return false;
    }
    if (!interval(col(statement_query.raw(), 2),
                  historical ? std::string() : col(statement_query.raw(), 3), as_of_) ||
        (bound_observed_at && col(statement_query.raw(), 4) > as_of_) ||
        col(statement_query.raw(), 5) == "forgotten" ||
        col(statement_query.raw(), 6) == "rejected" ||
        col(statement_query.raw(), 6) == "pending_review") {
        return false;
    }
    const auto evidence = Json::parse(col(statement_query.raw(), 0), nullptr, false);
    const auto parents = Json::parse(col(statement_query.raw(), 1), nullptr, false);
    if (!evidence.is_array() || !parents.is_array() || (evidence.empty() && parents.empty())) {
        return false;
    }
    for (const auto& ref : evidence) {
        if (!ref.is_object()) {
            return false;
        }
        const auto* const key = ref.contains("engram_ref") ? "engram_ref" : "engram_id";
        if (!ref.contains(key) || !ref[key].is_string()) {
            return false;
        }
        if (ref.contains("engram_ref") && ref.contains("engram_id") &&
            ref["engram_ref"] != ref["engram_id"]) {
            return false;
        }
        const auto source = ref[key].get<std::string>();
        if (source.empty() && !parents.empty()) {
            continue;
        }
        if (!engram(source)) {
            return false;
        }
        Stmt units(conn_.get().raw(),
                   "SELECT audience_json,observed_at FROM source_unit_meta WHERE tenant_id=? AND "
                   "engram_ref=?");
        units.bind(tenant_, source);
        while (units.step_row()) {
            const auto readers = Json::parse(col(units.raw(), 0), nullptr, false);
            if (!readers.is_array() || col(units.raw(), 1).empty() ||
                col(units.raw(), 1) > as_of_) {
                return false;
            }
            try {
                if (!covers(readers.get<Readers>(), audience_)) {
                    return false;
                }
            } catch (const Json::exception&) {
                return false;
            }
        }
    }
    for (const auto& parent : parents) {
        if (!parent.is_string() ||
            !visit(parent.get<std::string>(), path, fuel, historical, bound_observed_at)) {
            return false;
        }
    }
    path.erase(statement_id);
    return true;
}
bool ReaderPolicy::statement(const std::string& statement_id, bool historical,
                             bool bound_observed_at) const {
    std::unordered_set<std::string> path;
    std::size_t fuel = 4096;
    return visit(statement_id, path, fuel, historical, bound_observed_at);
}
Readers engram_readers(persistence::SqliteAdapter& adapter, const std::string& tenant,
                       const std::string& engram_id, const std::string& as_of) {
    Stmt presence_query(adapter.connection().raw(),
                        "SELECT cognizer_id FROM cognizer_presence_log WHERE tenant_id=?1 AND "
                        "engram_id=?2 UNION SELECT cognizer_id FROM cognizer_frontier_facts WHERE "
                        "tenant_id=?1 AND source_engram_id=?2");
    presence_query.bind(tenant, engram_id);
    Readers readers;
    while (presence_query.step_row()) {
        auto party = col(presence_query.raw(), 0);
        if (ReaderPolicy(adapter, tenant, {party}, as_of).engram(engram_id)) {
            readers.push_back(party);
        }
    }
    return canonical(std::move(readers));
}
ReaderLabel statement_label(persistence::SqliteAdapter& adapter, const std::string& tenant,
                            const std::string& statement_id, const std::string& as_of) {
    Stmt candidates(adapter.connection().raw(),
                    "SELECT cognizer_id FROM cognizer_presence_log WHERE tenant_id=?1 UNION SELECT "
                    "cognizer_id FROM cognizer_frontier_facts WHERE tenant_id=?1");
    candidates.bind(tenant);
    ReaderLabel label;
    label.valid_from = as_of;
    while (candidates.step_row()) {
        auto party = col(candidates.raw(), 0);
        if (ReaderPolicy(adapter, tenant, {party}, as_of).statement(statement_id)) {
            label.readers.push_back(party);
        }
    }
    Stmt validity_query(adapter.connection().raw(),
                        "SELECT valid_to FROM statements WHERE tenant_id=? AND id=?");
    validity_query.bind(tenant, statement_id);
    if (validity_query.step_row()) {
        label.valid_to = col(validity_query.raw(), 0);
    }
    label.readers = canonical(std::move(label.readers));
    return label;
}
}  // namespace starling::security
