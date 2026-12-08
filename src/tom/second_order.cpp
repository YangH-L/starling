#include "starling/tom/second_order.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <set>
#include <variant>
#include <vector>

#include "starling/bus/statement_writer.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/store/sqlite_statement_store.hpp"
#include "starling/extractor/extracted_statement.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/schema/canonicalize.hpp"
#include "starling/tom/depth_estimator.hpp"
#include "starling/tom/limiting.hpp"

namespace starling::tom::second_order {

using persistence::StmtHandle;
using persistence::detail::bind_sv;

namespace {

std::string col(sqlite3_stmt* h, int i) {
    return persistence::detail::column_text_exact(h, i);
}

struct SourceRow {
    bool found = false;
    std::string holder, subject, predicate, hash, observed_at, provenance;
    std::string evidence_json, affect_json, perceived_by_json;
    std::string modality;   // raw statements.modality string (lowercase StrEnum value)
    int nesting_depth = 0;
    int derived_depth = 0;
    double confidence = 0.0;
    double salience = 0.0;
};

SourceRow load_source(sqlite3* db, std::string_view tenant,
                      std::string_view stmt_id) {
    SourceRow r;
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db,
        "SELECT holder_id, subject_id, predicate, canonical_object_hash, "
        "observed_at, provenance, COALESCE(evidence_json,'[]'), nesting_depth, "
        "COALESCE(derived_depth,0), confidence, salience, "
        "COALESCE(affect_json,'{}'), modality, COALESCE(perceived_by_json,'[]') "
        "FROM statements WHERE id=? AND tenant_id=?",
        -1, &raw, nullptr) != SQLITE_OK) return r;
    StmtHandle h(raw);
    bind_sv(h.get(), 1, stmt_id);
    bind_sv(h.get(), 2, tenant);
    if (sqlite3_step(h.get()) != SQLITE_ROW) return r;
    r.found = true;
    r.holder = col(h.get(), 0); r.subject = col(h.get(), 1);
    r.predicate = col(h.get(), 2); r.hash = col(h.get(), 3);
    r.observed_at = col(h.get(), 4); r.provenance = col(h.get(), 5);
    r.evidence_json = col(h.get(), 6);
    r.nesting_depth = sqlite3_column_int(h.get(), 7);
    r.derived_depth = sqlite3_column_int(h.get(), 8);
    r.confidence = sqlite3_column_double(h.get(), 9);
    r.salience = sqlite3_column_double(h.get(), 10);
    r.affect_json = col(h.get(), 11);
    r.modality = col(h.get(), 12);
    r.perceived_by_json = col(h.get(), 13);
    return r;
}

std::string lookup_self(sqlite3* db, std::string_view tenant) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db,
        "SELECT id FROM cognizers WHERE tenant_id=? AND kind='self' LIMIT 1",
        -1, &raw, nullptr) != SQLITE_OK) return "";
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant);
    if (sqlite3_step(h.get()) == SQLITE_ROW) return col(h.get(), 0);
    return "";
}

std::string extract_engram_key(const nlohmann::json& obj, bool ref_only) {
    if (!obj.is_object()) {
        return "";
    }
    if (const auto ref_it = obj.find("engram_ref");
        ref_it != obj.end() && ref_it->is_string() &&
        !ref_it->get_ref<const std::string&>().empty()) {
        return ref_it->get_ref<const std::string&>();
    }
    if (ref_only) {
        return "";
    }
    if (const auto id_it = obj.find("engram_id");
        id_it != obj.end() && id_it->is_string() &&
        !id_it->get_ref<const std::string&>().empty()) {
        return id_it->get_ref<const std::string&>();
    }
    return "";
}

std::string parse_engram(const std::string& evidence_json, bool ref_only) {
    if (evidence_json.empty()) {
        return "";
    }
    const auto parsed = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_array()) {
        for (const auto& item : parsed) {
            std::string ref = extract_engram_key(item, ref_only);
            if (!ref.empty()) {
                return ref;
            }
        }
    } else if (parsed.is_object()) {
        return extract_engram_key(parsed, ref_only);
    }
    return "";
}

std::string first_engram(const std::string& evidence_json) {
    return parse_engram(evidence_json, /*ref_only=*/false);
}

bool has_explicit_engram_ref(const std::string& evidence_json) {
    return !parse_engram(evidence_json, /*ref_only=*/true).empty();
}

bool engram_exists(sqlite3* raw_db, std::string_view tenant, std::string_view engram_id) {
    if (engram_id.empty()) {
        return false;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db, "SELECT 1 FROM engrams WHERE id=? AND tenant_id=? LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, engram_id);
    bind_sv(stmt.get(), 2, tenant);
    return sqlite3_step(stmt.get()) == SQLITE_ROW;
}

std::vector<std::string> parse_unique_perceived_by(const std::string& json_text) {
    std::vector<std::string> out;
    if (json_text.empty()) {
        return out;
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return out;
    }
    std::set<std::string> seen;
    for (const auto& item : parsed) {
        if (!item.is_string()) {
            continue;
        }
        const auto& observer = item.get_ref<const std::string&>();
        if (!observer.empty() && seen.insert(observer).second) {
            out.push_back(observer);
        }
    }
    return out;
}

// 永久幂等:同 (holder, subject, predicate, object) 的 tom_inferred 已存在
// 即跳过(窗口限流之上的跨窗去重)。
bool already_modeled(sqlite3* db, std::string_view tenant,
                     std::string_view holder, std::string_view subject,
                     std::string_view object_hash) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db,
        "SELECT 1 FROM statements WHERE tenant_id=? AND holder_id=? AND "
        "subject_id=? AND predicate='believes' AND canonical_object_hash=? "
        "AND provenance='tom_inferred' LIMIT 1",
        -1, &raw, nullptr) != SQLITE_OK) return false;
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant);
    bind_sv(h.get(), 2, holder);
    bind_sv(h.get(), 3, subject);
    bind_sv(h.get(), 4, object_hash);
    return sqlite3_step(h.get()) == SQLITE_ROW;
}

Outcome write_nested(persistence::Connection& conn, std::string_view tenant,
                     std::string_view self_id, std::string_view subject_partner,
                     std::string_view object_stmt_id, const SourceRow& src,
                     bool mirror_authoritative = true) {
    Outcome out;
    const schema::CanonicalResult cr = schema::canonicalize_object(
        schema::CanonicalInput{std::string(object_stmt_id)});

    if (already_modeled(conn.raw(), tenant, self_id, subject_partner,
                        cr.sha256_hex)) {
        out.reason = "skip_already_modeled";
        return out;
    }
    limiting::PersistGateInput gate;
    gate.tenant_id = tenant;
    gate.holder_id = self_id;
    gate.subject_id = subject_partner;
    gate.predicate = "believes";
    gate.canonical_object_hash = cr.sha256_hex;
    gate.derived_depth = src.derived_depth;
    // decoupled from nesting_depth (Phase 1's nesting_depth_writer guards depth);
    // derived_depth remains the cascade guard
    gate.causation_chain_len = 0;
    gate.as_of_iso8601 = src.observed_at;
    if (!limiting::should_persist_tom_statement(conn, gate)) {
        out.reason = "gated_limiting";
        return out;
    }

    extractor::ExtractedStatement st;
    st.holder_id = std::string(self_id);
    st.holder_tenant_id = std::string(tenant);
    st.holder_perspective = schema::Perspective::FIRST_PERSON;
    st.subject_kind = "cognizer";
    st.subject_id = std::string(subject_partner);
    st.predicate = "believes";
    st.object_kind = "statement";
    st.object_value = std::string(object_stmt_id);
    st.canonical_object_hash = cr.sha256_hex;
    st.modality = schema::Modality::BELIEVES;
    st.polarity = schema::Polarity::POS;
    st.confidence = src.confidence * 0.9;   // 对他者信念建模的置信折减
    st.observed_at = src.observed_at;
    st.perceived_by = {std::string(self_id)};
    st.provenance = schema::StatementProvenance::TOM_INFERRED;
    st.review_status = schema::ReviewStatus::APPROVED;
    st.derived_from = {std::string(object_stmt_id)};

    const std::string span_key =
        "tom2:" + std::string(self_id) + ":" + std::string(subject_partner) + ":" +
        cr.sha256_hex;
    bus::StatementWriter writer(conn);
    const auto res = writer.write(st, first_engram(src.evidence_json), span_key,
                                  std::nullopt, mirror_authoritative);
    if (const auto* acc = std::get_if<bus::StatementWriteAccepted>(&res)) {
        out.persisted = true;
        out.persisted_count = 1;
        out.stmt_id = acc->stmt_id;
        out.stmt_ids = {acc->stmt_id};
    } else if (const auto* dup =
                   std::get_if<bus::StatementWriteChunkDuplicate>(&res)) {
        out.persisted = true;   // 已有等价行(review_requested),视作完成
        out.persisted_count = 1;
        out.stmt_id = dup->stmt_id;
        out.stmt_ids = {dup->stmt_id};
        out.reason = "chunk_duplicate";
    }
    if (out.persisted) {
        // salience 继承(源 ×0.8,下限保留出生中性值):tom_inferred 的采样
        // provenance 因子是 0.25,若停留在中性 0.0144,权重 0.0036 < w_min
        // ——嵌套行永远不被 Replay 采样巩固,META_BELIEF 永远查空。
        // P3.b1 phase 2:写收编进 StatementStore(best-effort:失败不影响 persisted)。
        try {
            store::SqliteStatementStore(conn).inherit_salience(
                out.stmt_id, tenant, src.salience * 0.8,
                src.affect_json.empty() ? "{}" : src.affect_json);
        } catch (...) {}
    }
    return out;
}

}  // namespace

Outcome maybe_persist_second_order(persistence::Connection& conn,
                                   std::string_view tenant_id,
                                   std::string_view source_stmt_id,
                                   bool audience_authoritative) {
    Outcome out;
    try {
        sqlite3* db = conn.raw();
        const SourceRow src = load_source(db, tenant_id, source_stmt_id);
        if (!src.found)                    { out.reason = "skip_no_source"; return out; }
        // sub-project A phase 4: an OCCURRED row is an episodic FACT (a temporal
        // event), not a contestable belief. ToM nesting models meta-beliefs over
        // beliefs only — skip events before any meta-belief would be produced.
        // Compare the raw column against the canonical StrEnum value rather than
        // round-tripping modality_from_string (which throws on the upper-case
        // values some test fixtures seed); only OCCURRED is gated, all other
        // modalities flow through untouched.
        if (src.modality == schema::to_string(schema::Modality::OCCURRED)) {
            out.reason = "skip_event";
            return out;
        }
        if (src.provenance != "user_input"){ out.reason = "skip_provenance"; return out; }
        // Phase 4: grounded mirroring — no skip_nested_source. A partner's real
        // depth-k belief mirrors to self depth-(k+1) for any k (the written depth
        // is derived structurally by NestingDepthWriter). Not estimator-gated: it
        // mirrors a belief the partner actually authored, so a gate would be a
        // tautological no-op. The self-holder skip below still stops self-cascade.
        if (src.holder.empty())            { out.reason = "skip_empty_holder"; return out; }

        const auto observers = parse_unique_perceived_by(src.perceived_by_json);
        if (!observers.empty() && audience_authoritative) {
            // Symmetric audience-gated second-order: model only for observers in
            // authoritative perceived_by (excluding src.holder), never falling back to lookup_self.
            bool saw_self = false;
            std::string last_skip_reason;
            for (const auto& observer : observers) {
                if (observer == src.holder) {
                    saw_self = true;
                    continue;
                }
                const Outcome one = write_nested(
                    conn, tenant_id, observer, src.holder, source_stmt_id, src);
                if (one.persisted) {
                    out.persisted = true;
                    out.persisted_count += one.persisted_count;
                    if (out.stmt_id.empty()) {
                        out.stmt_id = one.stmt_id;
                        out.reason = one.reason;
                    }
                    out.stmt_ids.insert(
                        out.stmt_ids.end(), one.stmt_ids.begin(), one.stmt_ids.end());
                } else if (!one.reason.empty()) {
                    last_skip_reason = one.reason;
                }
            }
            if (!out.persisted) {
                if (!last_skip_reason.empty()) {
                    out.reason = last_skip_reason;
                } else {
                    out.reason = saw_self ? "skip_self_holder" : "skip_no_observers";
                }
            }
            return out;
        }
        if (!observers.empty() && !audience_authoritative) {
            // Legacy per_holder fallback ({holder_id, interlocutor}): never fabricate
            // second-order rows for an un-audited interlocutor; model only if an
            // explicit kind='self' cognizer appears in observers AND is backed by
            // independent non-statement witness evidence when an engram is attached.
            const std::string self_id = lookup_self(db, tenant_id);
            if (self_id.empty())       { out.reason = "skip_no_self"; return out; }
            if (src.holder == self_id) { out.reason = "skip_self_holder"; return out; }
            if (std::ranges::find(observers, self_id) == observers.end()) {
                out.reason = "skip_not_perceived";
                return out;
            }
            SourceRow witnessed_src = src;
            bool w_authorized = false;
            const std::string eng = first_engram(src.evidence_json);
            if (!eng.empty() || has_explicit_engram_ref(src.evidence_json)) {
                const auto witness = cognizer::check_non_statement_witness(db, tenant_id, self_id, eng);
                if (!witness.authorized && witness.saw_metadata) {
                    out.reason = "skip_unwitnessed_interlocutor";
                    return out;
                }
                w_authorized = witness.authorized;
                if (witness.authorized && witness.earliest_witness_ts.has_value() &&
                    !witness.earliest_witness_ts->empty()) {
                    const auto cmp = persistence::try_compare_timestamps(
                        *witness.earliest_witness_ts, witnessed_src.observed_at);
                    if (cmp.has_value() && *cmp > 0) {
                        const auto norm = persistence::normalize_utc_timestamp(
                            *witness.earliest_witness_ts, /*require_tz=*/false);
                        witnessed_src.observed_at = norm.value_or(*witness.earliest_witness_ts);
                    }
                }
            }
            return write_nested(conn, tenant_id, self_id, src.holder,
                                source_stmt_id, witnessed_src, w_authorized);
        }

        // Empty perceived_by: preserve legacy fallback ONLY for bare SQL test fixtures;
        // any statement bound to an engram (explicit engram_ref or existing engram row)
        // skips directly so unperceived rows never leak to kind='self'.
        const std::string eng = first_engram(src.evidence_json);
        if (has_explicit_engram_ref(src.evidence_json) ||
            (!eng.empty() && engram_exists(db, tenant_id, eng))) {
            out.reason = "skip_empty_perceived_by";
            return out;
        }

        const std::string self_id = lookup_self(db, tenant_id);
        if (self_id.empty())               { out.reason = "skip_no_self"; return out; }
        if (src.holder == self_id)         { out.reason = "skip_self_holder"; return out; }
        return write_nested(conn, tenant_id, self_id, src.holder,
                            source_stmt_id, src);
    } catch (const std::exception& e) {
        out.reason = std::string("error:") + e.what();
        return out;
    }
}

Outcome persist_meta_belief(persistence::Connection& conn,
                            std::string_view tenant_id,
                            std::string_view partner_id,
                            std::string_view nested_stmt_id,
                            std::string_view as_of_iso8601) {
    Outcome out;
    try {
        sqlite3* db = conn.raw();
        const SourceRow src = load_source(db, tenant_id, nested_stmt_id);
        if (!src.found)            { out.reason = "skip_no_source"; return out; }
        if (src.nesting_depth < 1) { out.reason = "skip_not_nested"; return out; }
        if (src.holder != partner_id) { out.reason = "skip_holder_mismatch"; return out; }
        // Adaptive ToM Order(spec §主要流程-5):partner 须已 demonstrate 到正在
        // 被捏造的那一阶,否则不落库。Phase 4:depth-N 化——把 depth-k 源包成
        // depth-(k+1),gate 阈值随源深度走(target_order = src.nesting_depth+1)。
        const int target_order = src.nesting_depth + 1;
        if (depth_estimator::estimate(conn, partner_id, tenant_id,
                                      as_of_iso8601) < target_order) {
            out.reason = "gated_order";
            return out;
        }
        const std::string self_id = lookup_self(db, tenant_id);
        if (self_id.empty())       { out.reason = "skip_no_self"; return out; }
        return write_nested(conn, tenant_id, self_id, partner_id,
                            nested_stmt_id, src);
    } catch (const std::exception& e) {
        out.reason = std::string("error:") + e.what();
        return out;
    }
}

}  // namespace starling::tom::second_order
