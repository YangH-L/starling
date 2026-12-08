#include "starling/hippocampus/working_set.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "starling/affect/affect_vector.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/neocortex/common_ground_container.hpp"
#include "starling/neocortex/persona_container.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/prospective/commitment_engine.hpp"
#include "starling/retrieval/context_pack.hpp"
#include "starling/schema/common_ground_scope.hpp"
#include "starling/tom/common_ground.hpp"

#include <unordered_map>
#include <unordered_set>

namespace starling::hippocampus {

namespace {

// UTF-8 码点工具:估算与截断都按码点(与原 Python 实现的 len()/切片语义
// 对齐),截断绝不切断多字节序列。
bool is_continuation(unsigned char b) { return (b & 0xC0) == 0x80; }

std::size_t codepoint_count(std::string_view s) {
    std::size_t n = 0;
    for (const char ch : s) {
        if (!is_continuation(static_cast<unsigned char>(ch))) ++n;
    }
    return n;
}

std::string take_codepoints(std::string_view s, std::size_t n_codepoints) {
    std::size_t taken = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        if (!is_continuation(static_cast<unsigned char>(s[i]))) {
            if (taken == n_codepoints) break;
            ++taken;
        }
        ++i;
    }
    return std::string(s.substr(0, i));
}

// 行动关键优先;记忆吃剩余预算的大头。
constexpr std::array<std::string_view, 5> kPriority = {
    "pending_commitments", "persona", "common_ground", "relevant_memories", "affect",
};

std::string ws_now_utc_nanos_iso8601() {
    const auto now = std::chrono::system_clock::now();
    auto secs = std::chrono::time_point_cast<std::chrono::seconds>(now);
    if (secs > now) {
        secs -= std::chrono::seconds{1};
    }
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs).count();
    const std::time_t epoch_sec = std::chrono::system_clock::to_time_t(secs);
    std::tm utc_tm{};
    gmtime_r(&epoch_sec, &utc_tm);
    std::array<char, 32> date_buf{};
    const std::size_t date_len =
        std::strftime(date_buf.data(), date_buf.size(), "%Y-%m-%dT%H:%M:%S", &utc_tm);
    constexpr std::size_t kNanoDigits = 9;
    std::string nanos_str = std::to_string(nanos);
    if (nanos_str.size() < kNanoDigits) {
        nanos_str.insert(0, kNanoDigits - nanos_str.size(), '0');
    }
    std::string out;
    out.reserve(date_len + 1 + nanos_str.size() + 1);
    out.append(date_buf.data(), date_len);
    out.push_back('.');
    out.append(nanos_str);
    out.push_back('Z');
    return out;
}

}  // namespace

int estimate_tokens(std::string_view text) {
    return std::max<int>(1, static_cast<int>(codepoint_count(text) / 4));
}

std::string ContextBlock::render() const {
    static const std::map<std::string, std::string> kTitles = {
        {"persona", "## About me"},
        {"common_ground", "## What we share"},
        {"relevant_memories", "## Relevant memories"},
        {"pending_commitments", "## Pending commitments"},
        {"affect", "## Current tone"},
    };
    std::string out;
    for (const auto& b : blocks) {
        if (b.content.find_first_not_of(" \t\r\n") == std::string::npos) continue;
        if (!out.empty()) out += "\n\n";
        if (!b.title.empty()) {
            out += b.title;
        } else {
            const auto found = kTitles.find(b.label);
            out += (found != kTitles.end() ? found->second : "## " + b.label);
        }
        out += "\n";
        out += b.content;
    }
    return out;
}

ContextBlock assemble(const std::map<std::string, std::string>& sections,
                      int token_budget) {
    ContextBlock cb;
    int remaining = token_budget;
    for (const auto label : kPriority) {
        const auto it = sections.find(std::string(label));
        if (it == sections.end() || it->second.empty()) continue;
        const std::string& content = it->second;
        const int est = estimate_tokens(content);
        if (est <= remaining) {
            cb.blocks.emplace_back(std::string(label), content, est, std::string{});
            remaining -= est;
        } else {
            const std::size_t keep = static_cast<std::size_t>(std::max(0, remaining)) * 4;
            std::string cut = take_codepoints(content, keep);
            const int cut_est = estimate_tokens(cut);
            cb.blocks.emplace_back(std::string(label), std::move(cut), cut_est, std::string{});
            cb.truncated.push_back(std::string(label));
            remaining = 0;
        }
    }
    return cb;
}

ContextBlock build_working_set(persistence::SqliteAdapter& adapter,
                               retrieval::SemanticRetriever& retriever,
                               const WorkingSetParams& p) {
    std::map<std::string, std::string> sections;
    std::string effective_as_of;
    if (!p.as_of.empty()) {
        const auto norm = persistence::normalize_utc_timestamp(p.as_of, /*require_tz=*/true);
        if (!norm) {
            throw std::invalid_argument("build_working_set: invalid as_of timestamp");
        }
        effective_as_of = *norm;
    } else {
        effective_as_of = ws_now_utc_nanos_iso8601();
    }
    effective_as_of = persistence::apply_holder_read_cutoff(
        adapter.connection().raw(), p.tenant_id, p.agent_id, effective_as_of, p.use_holder_cutoff);

    // persona: strict_holder_scope skips cross-holder PersonaContainer and
    // builds an interlocutor profile strictly from holder_id=p.agent_id rows.
    if (p.strict_holder_scope) {
        if (!p.agent_id.empty() && !p.interlocutor.empty()) {
            sqlite3* raw_db = adapter.connection().raw();
            const char* state_clause = p.include_volatile
                ? "  AND consolidation_state IN ('volatile','consolidated','archived') "
                : "  AND consolidation_state IN ('consolidated','archived') ";
            const std::string sql = std::string(
                "SELECT predicate, object_value, polarity FROM statements "
                "WHERE tenant_id = ?1 AND holder_id = ?2 AND subject_id = ?3 "
                "  AND object_kind <> 'statement' "
                "  AND LOWER(modality) <> 'commits' "
                "  AND provenance <> 'tom_inferred' ") +
                state_clause +
                "  AND review_status = 'approved' "
                "  AND (perceived_by_json IS NULL OR perceived_by_json = '' "
                "       OR (json_valid(perceived_by_json) AND json_type(perceived_by_json) = 'array' "
                "           AND (json_array_length(perceived_by_json) = 0 "
                "                OR EXISTS (SELECT 1 FROM json_each(perceived_by_json) AS _pb "
                "                           WHERE _pb.value = ?2)))) "
                "  AND starling_ts_key(?4) IS NOT NULL "
                "  AND (observed_at IS NULL OR observed_at = '' "
                "       OR (starling_ts_key(observed_at) IS NOT NULL AND starling_ts_key(observed_at) <= starling_ts_key(?4))) "
                "  AND (valid_from IS NULL OR valid_from = '' "
                "       OR (starling_ts_key(valid_from) IS NOT NULL AND starling_ts_key(valid_from) <= starling_ts_key(?4))) "
                "  AND (valid_to IS NULL OR valid_to = '' "
                "       OR (starling_ts_key(valid_to) IS NOT NULL AND starling_ts_key(valid_to) > starling_ts_key(?4))) "
                "ORDER BY salience DESC, starling_ts_key(observed_at) DESC, observed_at DESC LIMIT 10";
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(raw_db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
                throw persistence::detail::make_sqlite_error(
                    raw_db, "build_working_set: strict persona prepare");
            }
            persistence::StmtHandle stmt(raw);
            persistence::detail::bind_sv(stmt.get(), 1, p.tenant_id);
            persistence::detail::bind_sv(stmt.get(), 2, p.agent_id);
            persistence::detail::bind_sv(stmt.get(), 3, p.interlocutor);
            persistence::detail::bind_sv(stmt.get(), 4, effective_as_of);
            std::string persona_text;
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                const std::string pred = persistence::detail::column_text_exact(stmt.get(), 0);
                const std::string obj = persistence::detail::column_text_exact(stmt.get(), 1);
                const std::string pol = persistence::detail::column_text_exact(stmt.get(), 2);
                if (!persona_text.empty()) {
                    persona_text += "; ";
                }
                std::string entry_text;
                entry_text.reserve(pred.size() + 2 + obj.size());
                entry_text.append(pred);
                entry_text.append(": ");
                entry_text.append(obj);
                persona_text += retrieval::format_polarity_scope(entry_text, pol);
            }
            if (!persona_text.empty()) {
                sections["persona"] = std::move(persona_text);
            }
        }
    } else {
        const auto pv = neocortex::PersonaContainer(adapter).read(
            adapter.connection(), p.tenant_id, p.agent_id);
        if (pv.found && !pv.dimensions.empty()) {
            std::string s;
            for (const auto& [k, v] : pv.dimensions) {
                if (!s.empty()) s += "; ";
                s += k + ": " + v;
            }
            sections["persona"] = std::move(s);
        }
    }

    // common_ground <- canonical party-scope key 的已 grounded 共识。
    {
        if (!p.agent_id.empty() && !p.interlocutor.empty() &&
            p.agent_id != p.interlocutor) {
            const std::string ref = schema::common_ground_ref(
                {p.agent_id, p.interlocutor});
            if (p.strict_holder_scope) {
                sqlite3* raw_db = adapter.connection().raw();
                std::vector<std::string> canonical_parties{p.agent_id, p.interlocutor};
                std::ranges::sort(canonical_parties);

                // Load container timestamps first so tied updated_at == min_ledger_created_at
                // can verify whether the ledger itself produced the grounded state at container_ts.
                std::string content_json;
                std::string container_created_at;
                std::string container_updated_at;
                {
                    const char* cg_sql =
                        "SELECT content_json, COALESCE(created_at, ''), COALESCE(updated_at, '') "
                        "FROM containers "
                        "WHERE tenant_id = ?1 AND holder_id = ?2 AND kind = 'common_ground' "
                        "  AND (created_at IS NULL OR created_at = '' "
                        "       OR (starling_ts_key(?3) IS NOT NULL "
                        "           AND starling_ts_key(created_at) IS NOT NULL "
                        "           AND starling_ts_key(created_at) <= starling_ts_key(?3))) "
                        "LIMIT 1";
                    sqlite3_stmt* raw = nullptr;
                    if (sqlite3_prepare_v2(raw_db, cg_sql, -1, &raw, nullptr) != SQLITE_OK) {
                        throw persistence::detail::make_sqlite_error(
                            raw_db, "build_working_set: strict common_ground container prepare");
                    }
                    persistence::StmtHandle stmt(raw);
                    persistence::detail::bind_sv(stmt.get(), 1, p.tenant_id);
                    persistence::detail::bind_sv(stmt.get(), 2, ref);
                    persistence::detail::bind_sv(stmt.get(), 3, effective_as_of);
                    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                        content_json = persistence::detail::column_text_exact(stmt.get(), 0);
                        container_created_at = persistence::detail::column_text_exact(stmt.get(), 1);
                        container_updated_at = persistence::detail::column_text_exact(stmt.get(), 2);
                    }
                }
                const std::string& container_ts =
                    !container_updated_at.empty() ? container_updated_at : container_created_at;

                // P2 #6 / P2 #8: Reconstruct common_ground membership at effective_as_of using
                // the shared act-history + legacy-row helper so future acts never hide valid history.
                auto ts_le = [](std::string_view lhs, std::string_view rhs) -> bool {
                    const auto cmp = persistence::try_compare_timestamps(lhs, rhs);
                    return cmp.has_value() && *cmp <= 0;
                };
                std::vector<std::string> candidate_stmt_ids;
                std::unordered_set<std::string> ledger_stmt_ids_as_of;
                std::unordered_map<std::string, std::string> min_ledger_created_at;
                std::unordered_set<std::string> undated_ledger_sids;
                std::unordered_map<std::string, std::unordered_set<std::string>>
                    ledger_statuses_at_container_ts;
                if (persistence::detail::table_exists(raw_db, "common_ground")) {
                    const char* cg_rows_sql =
                        "SELECT id, statement_id, status, parties_json, "
                        "       COALESCE(created_at,''), COALESCE(grounded_at,''), "
                        "       COALESCE(expired_at,''), COALESCE(superseded_by,''), "
                        "       COALESCE(updated_at,'') "
                        "FROM common_ground WHERE tenant_id = ?1";
                    sqlite3_stmt* cg_raw = nullptr;
                    if (sqlite3_prepare_v2(raw_db, cg_rows_sql, -1, &cg_raw, nullptr) != SQLITE_OK) {
                        throw persistence::detail::make_sqlite_error(
                            raw_db, "build_working_set: strict common_ground prepare");
                    }
                    persistence::StmtHandle cg_h(cg_raw);
                    persistence::detail::bind_sv(cg_h.get(), 1, p.tenant_id);

                    while (sqlite3_step(cg_h.get()) == SQLITE_ROW) {
                        const auto col_s = [&](int idx) {
                            return persistence::detail::column_text_exact(cg_h.get(), idx);
                        };
                        const auto parsed_parties =
                            schema::parse_common_ground_parties_json(col_s(3));
                        if (!parsed_parties || *parsed_parties != canonical_parties) {
                            continue;
                        }
                        const std::string cg_id = col_s(0);
                        const std::string stmt_id = col_s(1);
                        if (stmt_id.empty()) {
                            continue;
                        }
                        const std::string cur_status = col_s(2);
                        const std::string created_at = col_s(4);
                        const std::string grounded_at = col_s(5);
                        const std::string expired_at = col_s(6);
                        const std::string superseded_by = col_s(7);
                        const std::string updated_at = col_s(8);
                        if (created_at.empty() ||
                            !persistence::canonical_utc_timestamp_key(created_at).has_value()) {
                            undated_ledger_sids.insert(stmt_id);
                        } else {
                            auto found_min = min_ledger_created_at.find(stmt_id);
                            if (found_min == min_ledger_created_at.end()) {
                                min_ledger_created_at.emplace(stmt_id, created_at);
                            } else {
                                const auto cmp = persistence::try_compare_timestamps(
                                    created_at, found_min->second);
                                if (cmp.has_value() && *cmp < 0) {
                                    found_min->second = created_at;
                                }
                            }
                            if (!container_ts.empty()) {
                                const auto cmp_ct = persistence::try_compare_timestamps(
                                    created_at, container_ts);
                                if (cmp_ct.has_value() && *cmp_ct == 0) {
                                    auto& statuses = ledger_statuses_at_container_ts[stmt_id];
                                    const auto at_ct = tom::common_ground::resolve_state_as_of(
                                        raw_db, p.tenant_id, cg_id, cur_status, created_at,
                                        grounded_at, expired_at, superseded_by, updated_at,
                                        container_ts);
                                    if (!at_ct.superseded && !at_ct.status.empty()) {
                                        statuses.insert(at_ct.status);
                                    }
                                    if (!grounded_at.empty()) {
                                        const auto gcmp = persistence::try_compare_timestamps(
                                            grounded_at, container_ts);
                                        if (gcmp.has_value() && *gcmp <= 0) {
                                            statuses.insert("grounded");
                                        }
                                    }
                                    if (persistence::detail::table_exists(raw_db, "grounding_acts")) {
                                        sqlite3_stmt* act_raw = nullptr;
                                        if (sqlite3_prepare_v2(
                                                raw_db,
                                                "SELECT act, COALESCE(occurred_at, '') FROM grounding_acts "
                                                "WHERE tenant_id = ?1 AND common_ground_id = ?2",
                                                -1, &act_raw, nullptr) == SQLITE_OK) {
                                            persistence::StmtHandle act_stmt(act_raw);
                                            persistence::detail::bind_sv(act_stmt.get(), 1, p.tenant_id);
                                            persistence::detail::bind_sv(act_stmt.get(), 2, cg_id);
                                            while (sqlite3_step(act_stmt.get()) == SQLITE_ROW) {
                                                const std::string act =
                                                    persistence::detail::column_text_exact(act_stmt.get(), 0);
                                                const std::string occ =
                                                    persistence::detail::column_text_exact(act_stmt.get(), 1);
                                                const auto ocmp = occ.empty()
                                                    ? std::nullopt
                                                    : persistence::try_compare_timestamps(
                                                          occ, container_ts);
                                                if (!ocmp.has_value() || *ocmp > 0) {
                                                    continue;
                                                }
                                                if (act == "acknowledge") {
                                                    statuses.insert("grounded");
                                                } else if (act == "repair") {
                                                    statuses.insert("suspected_diverge");
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        const auto hist = tom::common_ground::resolve_state_as_of(
                            raw_db, p.tenant_id, cg_id, cur_status, created_at, grounded_at,
                            expired_at, superseded_by, updated_at, effective_as_of);
                        if (!hist.status.empty() || hist.superseded ||
                            (!created_at.empty() && ts_le(created_at, effective_as_of))) {
                            ledger_stmt_ids_as_of.insert(stmt_id);
                        }
                        if (hist.status == "grounded" && !hist.superseded) {
                            candidate_stmt_ids.push_back(stmt_id);
                        }
                    }
                }

                if (!content_json.empty()) {
                    const auto parsed = nlohmann::json::parse(content_json, nullptr, false);
                    std::unordered_set<std::string> legacy_mat_sids;
                    if (parsed.is_object() && parsed.contains("legacy_materialized") &&
                        parsed["legacy_materialized"].is_object()) {
                        const auto& legacy_mat = parsed["legacy_materialized"];
                        for (const char* bkey : {"grounded", "asserted_unack", "suspected_diverge"}) {
                            if (!legacy_mat.contains(bkey) || !legacy_mat[bkey].is_array()) {
                                continue;
                            }
                            for (const auto& entry : legacy_mat[bkey]) {
                                if (!entry.is_string()) {
                                    continue;
                                }
                                const auto& sid = entry.get_ref<const std::string&>();
                                if (sid.empty() || ledger_stmt_ids_as_of.contains(sid) ||
                                    !legacy_mat_sids.insert(sid).second) {
                                    continue;
                                }
                                if (std::string_view(bkey) == "grounded") {
                                    candidate_stmt_ids.push_back(sid);
                                }
                            }
                        }
                    }
                    if (parsed.is_object() && parsed.contains("grounded") && parsed["grounded"].is_array()) {
                        for (const auto& entry : parsed["grounded"]) {
                            if (!entry.is_string()) {
                                continue;
                            }
                            const auto& sid = entry.get_ref<const std::string&>();
                            if (sid.empty() || ledger_stmt_ids_as_of.contains(sid) ||
                                legacy_mat_sids.contains(sid) ||
                                undated_ledger_sids.contains(sid)) {
                                continue;
                            }
                            if (const auto found_min = min_ledger_created_at.find(sid);
                                found_min != min_ledger_created_at.end()) {
                                const auto cmp = container_ts.empty()
                                    ? std::nullopt
                                    : persistence::try_compare_timestamps(container_ts, found_min->second);
                                bool allow_pre_ledger = cmp.has_value() && *cmp < 0;
                                if (!allow_pre_ledger && cmp.has_value() && *cmp == 0 &&
                                    !container_created_at.empty() && !container_updated_at.empty()) {
                                    const auto cmp_crt = persistence::try_compare_timestamps(
                                        container_created_at, found_min->second);
                                    const auto st_it = ledger_statuses_at_container_ts.find(sid);
                                    const bool matched_at_container =
                                        (st_it != ledger_statuses_at_container_ts.end() &&
                                         st_it->second.contains("grounded"));
                                    allow_pre_ledger =
                                        cmp_crt.has_value() && *cmp_crt < 0 && !matched_at_container;
                                }
                                if (!allow_pre_ledger) {
                                    continue;
                                }
                            }
                            candidate_stmt_ids.push_back(sid);
                        }
                    }
                }

                if (!candidate_stmt_ids.empty()) {
                    const char* st_sql =
                        "SELECT subject_id, predicate, object_value, COALESCE(polarity, 'pos') "
                        "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
                    sqlite3_stmt* sraw = nullptr;
                    if (sqlite3_prepare_v2(raw_db, st_sql, -1, &sraw, nullptr) != SQLITE_OK) {
                        throw persistence::detail::make_sqlite_error(
                            raw_db, "build_working_set: strict common_ground stmt prepare");
                    }
                    persistence::StmtHandle stmt(sraw);
                    std::unordered_map<std::string, std::unordered_set<std::string>> vis_cache;
                    std::unordered_set<std::string> seen_sids;
                    std::string cg_text;
                    for (const auto& sid : candidate_stmt_ids) {
                        if (!seen_sids.insert(sid).second) {
                            continue;
                        }
                        if (!tom::common_ground::statement_is_eligible_for_parties(
                                adapter, p.tenant_id, sid, canonical_parties,
                                effective_as_of, p.include_volatile, &vis_cache)) {
                            continue;
                        }
                        sqlite3_reset(stmt.get());
                        sqlite3_clear_bindings(stmt.get());
                        persistence::detail::bind_sv(stmt.get(), 1, sid);
                        persistence::detail::bind_sv(stmt.get(), 2, p.tenant_id);
                        if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
                            continue;
                        }
                        auto col_str = [&](int col) {
                            return persistence::detail::column_text_exact(stmt.get(), col);
                        };
                        if (!cg_text.empty()) {
                            cg_text += '\n';
                        }
                        cg_text += "- ";
                        cg_text += retrieval::format_statement_proposition(
                            col_str(0), col_str(1), col_str(2), col_str(3));
                    }
                    if (!cg_text.empty()) {
                        sections["common_ground"] = std::move(cg_text);
                    }
                }
            } else {
                const auto common_ground = neocortex::CommonGroundContainer(adapter).read(
                    adapter.connection(), p.tenant_id, ref,
                    effective_as_of, p.include_volatile);
                if (common_ground.found && !common_ground.grounded.empty()) {
                    std::string cg_text;
                    for (const auto& item : common_ground.grounded) {
                        if (!cg_text.empty()) {
                            cg_text += '\n';
                        }
                        cg_text += "- ";
                        cg_text += item;
                    }
                    sections["common_ground"] = std::move(cg_text);
                }
            }
        }
    }

    // relevant_memories(+affect 峰值)← 语义召回,goal 为空则两区缺省。
    std::vector<retrieval::SemanticScored> hits;
    if (!p.goal.empty() && p.recall_k > 0) {
        retrieval::SemanticRetrieverParams rp;
        rp.tenant_id                 = p.tenant_id;
        rp.holder_id                 = p.agent_id;
        rp.holder_perspective        = "first_person";
        rp.query_text                = p.goal;
        rp.k                         = p.recall_k;
        rp.include_volatile          = p.include_volatile;
        rp.exclude_tom_inferred      = p.strict_holder_scope;
        rp.exclude_statement_objects = p.strict_holder_scope;
        rp.as_of_iso8601             = effective_as_of;
        auto raw_hits = retriever.vector_recall(adapter.connection(), rp).rows;
        if (p.strict_holder_scope) {
            for (auto& hit : raw_hits) {
                if (hit.row.object_kind == "statement" ||
                    hit.row.provenance == "tom_inferred") {
                    continue;
                }
                hits.push_back(std::move(hit));
                if (std::cmp_greater_equal(hits.size(), p.recall_k)) {
                    break;
                }
            }
        } else {
            hits = std::move(raw_hits);
        }
        if (!hits.empty()) {
            std::string s;
            for (const auto& h : hits) {
                if (!s.empty()) s += "\n";
                s += "- " + retrieval::format_statement_proposition(
                                h.row.subject_id, h.row.predicate,
                                h.row.object_value, h.row.polarity);
            }
            sections["relevant_memories"] = std::move(s);
        }
    }

    // pending_commitments ← 前瞻环;fired → ⚠ DUE(B3 提醒闭环)。
    {
        const auto pend = prospective::CommitmentEngine(adapter).pending(
            adapter.connection(), p.tenant_id, p.agent_id, p.interlocutor,
            effective_as_of, p.include_volatile, /*live_trigger_mode=*/p.as_of.empty());
        if (!pend.empty()) {
            std::string s;
            for (const auto& c : pend) {
                if (!s.empty()) s += "\n";
                s += "- ";
                if (c.fired) s += "⚠ DUE: ";
                s += retrieval::format_statement_proposition(
                    c.subject_id, c.predicate, c.object_value, c.polarity);
                if (!c.deadline.empty()) s += " (by " + c.deadline + ")";
            }
            sections["pending_commitments"] = std::move(s);
        }
    }

    // affect ← 召回行 affect_json 的 salience 峰值。
    {
        double peak = 0.0;
        bool have = false;
        for (const auto& h : hits) {
            const std::string& aj = h.row.affect_json;
            if (aj.empty() || aj == "{}") continue;
            const double s = affect::salience(affect::parse_affect_json(aj), 1.0);
            if (s > peak) {
                peak = s;
                have = true;
            }
        }
        if (have) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "salience %.2f", peak);
            sections["affect"] = buf;
        }
    }

    ContextBlock result = assemble(sections, p.token_budget);
    if (p.strict_holder_scope && !p.interlocutor.empty()) {
        for (auto& block : result.blocks) {
            if (block.label == "persona") {
                block.title = "## About " + p.interlocutor;
            }
        }
    }
    return result;
}

}  // namespace starling::hippocampus
