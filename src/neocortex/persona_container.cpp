#include "starling/neocortex/persona_container.hpp"
#include "starling/security/reader_policy.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/bus/outbox_writer.hpp"
#include "starling/crypto/sha256.hpp"
#include "starling/evidence/uuid_v4.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <utility>

namespace starling::neocortex {
using Json = nlohmann::json;
using persistence::Stmt;

namespace {
std::string col(sqlite3_stmt* statement, int column_index) {
    const void* bytes = sqlite3_column_text(statement, column_index);
    return bytes != nullptr
               ? std::string(
                     static_cast<const char*>(bytes),
                     static_cast<std::size_t>(sqlite3_column_bytes(statement, column_index)))
             : std::string();
}
Json parse(const std::string& text) {
    auto parsed = Json::parse(text, nullptr, false);
    return parsed.is_object() ? parsed : Json::object();
}
}  // namespace

PersonaContainer::PersonaContainer(persistence::SqliteAdapter& adapter) : adapter_(adapter) {}

void PersonaContainer::rebuild(persistence::Connection& conn, std::string_view tenant_id,
                               std::string_view holder_id, const std::vector<AnchorStatement>& sources,
                               std::string_view now_iso) {
    if (tenant_id.empty() || holder_id.empty() || now_iso.empty()) {
        throw std::invalid_argument("persona scope/time required");
    }
    persistence::TransactionGuard transaction(conn);  // SAVEPOINT-safe subscriber path
    const std::string tenant(tenant_id);
    const std::string holder(holder_id);
    const std::string observed_at(now_iso);
    const std::string key = tenant + "\x1f" + holder;
    Stmt get(conn.raw(), "SELECT id,version,content_json FROM containers WHERE tenant_id=? AND holder_id=? AND kind='persona'");
    get.bind(tenant, holder);
    const bool found = get.step_row();
    const std::string persona_id = found ? col(get.raw(), 0) : evidence::generate_uuid_v4();
    const auto version = found ? sqlite3_column_int64(get.raw(), 1) : 0;
    const auto old = found ? parse(col(get.raw(), 2)) : Json::object();
    const auto cached = version_cache_.find(key);
    if (cached != version_cache_.end() && cached->second != version) {
        throw ConcurrentRebuildError();
    }

    if (old.contains("slots")) {
        const auto from = old.value("valid_from", std::string());
        if (!from.empty() && observed_at < from) {
            throw std::invalid_argument("persona rebuild cannot backdate a materialized version");
        }
    }

    // A public source cannot influence a private slot's arbitration or vice versa.
    struct Group {
        std::string dimension;
        security::ReaderLabel label;
        std::vector<AnchorStatement> anchors;
    };
    std::map<std::string, Group> groups;
    std::set<std::string> rebuilt_reader_groups;
    for (const auto& source : sources) {
        auto label = security::statement_label(adapter_, tenant, source.stmt_id, observed_at);
        if (label.readers.empty()) {
            continue;
        }
        const auto readers_key = Json(label.readers).dump();
        rebuilt_reader_groups.insert(readers_key);
        const auto group_key = Json::array({source.dimension, label.readers, label.valid_to}).dump();
        auto& group = groups[group_key];
        group.dimension = source.dimension;
        group.label = std::move(label);
        group.anchors.push_back(source);
    }

    Json slots = Json::array();
    Json dimensions = Json::object();
    const auto bucket = bus::compute_window_bucket("persona.suspected_diverge", std::chrono::system_clock::now());

    for (const auto& [ignored, g] : groups) {
        (void)ignored;
        const AnchorStatement* self = nullptr;
        const AnchorStatement* profile = nullptr;
        std::vector<std::string> ids;
        for (const auto& anchor : g.anchors) {
            ids.push_back(anchor.stmt_id);
            auto*& best = (anchor.anchor_type == "self_model_anchor") ? self : profile;
            if ((best == nullptr) || anchor.confidence > best->confidence
                || (anchor.confidence == best->confidence && anchor.stmt_id < best->stmt_id)) {
                best = &anchor;
            }
        }
        ids = security::canonical(std::move(ids));
        const bool diverged = (self != nullptr) && (profile != nullptr) &&
                              self->value != profile->value
            && std::abs(self->confidence - profile->confidence) >= kDivergeThreshold;
        const auto* best = self != nullptr ? self : profile;
        Json slot = {
            {"dimension", g.dimension},
            {"value", diverged ? Json(nullptr) : Json(best->value)},
            {"confidence", diverged ? 0.0 : best->confidence},
            {"suspected_diverge", diverged},
            {"source_statement_ids", ids},
            {"readers", g.label.readers},
            {"valid_from", observed_at},
            {"valid_to", g.label.valid_to},
        };
        slots.push_back(slot);
        // Compatibility shape is stored only; scoped reads always use the slots below.
        if (!dimensions.contains(g.dimension)) {
            dimensions[g.dimension] = slot;
        }
        if (diverged) {
            bus::BusEvent event;
            event.tenant_id = tenant;
            event.event_type = "persona.suspected_diverge";
            event.primary_id = holder;
            event.aggregate_id = holder;
            const std::string readers_hash =
                crypto::sha256_hex(Json(g.label.readers).dump()).substr(0, 16);
            event.payload_json =
                Json{{"dimension", g.dimension}, {"readers_hash", readers_hash}}.dump();
            const std::string diverge_scope = g.dimension + ":" + readers_hash;
            event.idempotency_key = bus::compute_idempotency_key(event.event_type, holder, holder,
                                                                 diverge_scope, bucket);
            try {
                bus::OutboxWriter(conn).append_already_delivered(event);
            } catch (const persistence::SqliteError& err) {
                if (err.code() != SQLITE_CONSTRAINT_UNIQUE) {
                    throw;
                }
            }
        }
    }

    // Non-interference across reader groups: preserve untouched reader-group slots in
    // `slots` so a private rebuild never wipes out another audience's prior public slot,
    // while archiving superseded slots of rebuilt reader groups into `history`.
    Json history = old.value("history", Json::array());
    if (!history.is_array()) {
        history = Json::array();
    }
    if (old.contains("slots") && old["slots"].is_array()) {
        const auto old_version_from = old.value("valid_from", std::string());
        Json archived_slots = Json::array();
        for (const auto& old_slot : old["slots"]) {
            if (!old_slot.is_object() || !old_slot.contains("readers") || !old_slot["readers"].is_array()) {
                continue;
            }
            std::string old_readers_key;
            try {
                old_readers_key = Json(security::canonical(old_slot["readers"].get<security::Readers>())).dump();
            } catch (const std::exception&) {
                continue;
            }
            const bool touched = sources.empty() || rebuilt_reader_groups.contains(old_readers_key);
            if (!touched) {
                slots.push_back(old_slot);
                const auto dim = old_slot.value("dimension", std::string());
                if (!dim.empty() && !dimensions.contains(dim)) {
                    dimensions[dim] = old_slot;
                }
            } else {
                const auto slot_from = old_slot.value("valid_from", old_version_from);
                if (observed_at > slot_from) {
                    Json closed = old_slot;
                    const auto existing_to = closed.value("valid_to", std::string());
                    if (existing_to.empty() || observed_at < existing_to) {
                        closed["valid_to"] = observed_at;
                    }
                    archived_slots.push_back(std::move(closed));
                }
            }
        }
        if (!archived_slots.empty()) {
            history.push_back(Json{{"valid_from", old_version_from},
                                   {"valid_to", observed_at},
                                   {"slots", std::move(archived_slots)}});
        }
    }

    const auto content = Json{
        {"dimensions", dimensions},
        {"slots", slots},
        {"valid_from", observed_at},
        {"history", history}}.dump();
    const auto scope = Json{{"model", "DLM-reader-intersection"}}.dump();
    if (!found) {
        Stmt put(conn.raw(), "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,content_json,version,created_at,updated_at) VALUES(?,?,'persona',?,?,?,1,?,?)");
        put.bind(persona_id, tenant, holder, scope, content, observed_at, observed_at);
        put.step_done();
    } else {
        Stmt put(conn.raw(), "UPDATE containers SET content_json=?,scope_descriptor=?,version=version+1,updated_at=? WHERE tenant_id=? AND holder_id=? AND kind='persona' AND version=?");
        put.bind(content, scope, observed_at, tenant, holder, static_cast<std::int64_t>(version));
        put.step_done();
        if (sqlite3_changes(conn.raw()) != 1) {
            throw ConcurrentRebuildError();
        }
    }
    transaction.commit();
    version_cache_[key] = version + 1;
}

PersonaView PersonaContainer::read(persistence::Connection& conn, std::string_view tenant_id,
                                   std::string_view holder_id, const std::vector<std::string>& audience_parties,
                                   std::string_view as_of) {
    PersonaView view;
    view.tenant_id = std::string(tenant_id);
    view.holder_id = std::string(holder_id);
    auto audience = audience_parties;
    if (audience.empty()) {
        audience.emplace_back(holder_id);
    }
    const auto snapshot_time = as_of.empty() ? security::utc_now() : std::string(as_of);
    security::ReaderPolicy policy(conn, std::string(tenant_id), audience, snapshot_time);
    Stmt get(conn.raw(), "SELECT content_json,version FROM containers WHERE tenant_id=? AND holder_id=? AND kind='persona'");
    get.bind(tenant_id, holder_id);
    if (!get.step_row()) {
        return view;
    }
    auto data = parse(col(get.raw(), 0));
    view.version = sqlite3_column_int(get.raw(), 1);
    view.found = true;

    std::vector<Json> candidate_slots;
    if (data.contains("slots") && data["slots"].is_array()) {
        for (const auto& slot : data["slots"]) {
            candidate_slots.push_back(slot);
        }
    }
    if (data.contains("history") && data["history"].is_array()) {
        for (const auto& entry : data["history"]) {
            if (!entry.is_object()) continue;
            const auto entry_to = entry.value("valid_to", std::string());
            if (entry.contains("slots") && entry["slots"].is_array()) {
                for (const auto& slot : entry["slots"]) {
                    if (!slot.is_object()) {
                        continue;
                    }
                    Json copy = slot;
                    if (copy.value("valid_to", std::string()).empty() && !entry_to.empty()) {
                        copy["valid_to"] = entry_to;
                    }
                    candidate_slots.push_back(std::move(copy));
                }
            }
        }
    }
    if (candidate_slots.empty()) {
        return view;  // legacy unlabelled snapshots cannot be exported
    }

    // Select the winning authorized slot per dimension: newest valid_from first, then highest confidence.
    struct Winner {
        std::string valid_from;
        double confidence = -1.0;
    };
    std::map<std::string, Winner> winners;
    for (const auto& slot : candidate_slots) {
        try {
            if (!slot.is_object()) {
                continue;
            }
            const auto slot_from = slot.at("valid_from").get<std::string>();
            if (!security::covers(slot.at("readers").get<security::Readers>(), audience)
                ||
                slot_from > snapshot_time) {
                continue;
            }
            const auto until = slot.value("valid_to", std::string());
            if (!until.empty() && snapshot_time >= until) {
                continue;
            }
            const auto ids = slot.at("source_statement_ids").get<std::vector<std::string>>();
            if (ids.empty() || !std::all_of(ids.begin(), ids.end(), [&](const auto& statement_id) {
                    return policy.statement(statement_id);
                })) {
                continue;
            }
            const auto dimension = slot.at("dimension").get<std::string>();
            const bool diverged = slot.value("suspected_diverge", false);
            const double score = diverged ? 0.0 : slot.value("confidence", 0.0);
            const auto winner = winners.find(dimension);
            const bool newer =
                (winner == winners.end()) || (slot_from > winner->second.valid_from) ||
                (slot_from == winner->second.valid_from && score > winner->second.confidence);
            if (!newer) {
                continue;
            }
            winners[dimension] = {slot_from, score};
            if (diverged) {
                view.dimensions.erase(dimension);
                view.source_statement_ids[dimension] = ids;
                continue;
            }
            if (!slot.at("value").is_string()) {
                continue;
            }
            view.dimensions[dimension] = slot["value"].get<std::string>();
            view.source_statement_ids[dimension] = ids;
        } catch (const Json::exception&) {
            continue;
        }
    }
    return view;
}

}  // namespace starling::neocortex
