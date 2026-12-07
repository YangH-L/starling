#include "starling/hippocampus/working_set.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>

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
            const auto it = kTitles.find(b.label);
            out += (it != kTitles.end() ? it->second : "## " + b.label);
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
            cb.blocks.push_back({std::string(label), content, est, {}});
            remaining -= est;
        } else {
            const std::size_t keep = static_cast<std::size_t>(std::max(0, remaining)) * 4;
            std::string cut = take_codepoints(content, keep);
            const int cut_est = estimate_tokens(cut);
            cb.blocks.push_back({std::string(label), std::move(cut), cut_est, {}});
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
        effective_as_of = persistence::detail::iso8601_utc(std::chrono::system_clock::now());
    }
    effective_as_of = persistence::apply_holder_read_cutoff(
        adapter.connection().raw(), p.tenant_id, p.agent_id, effective_as_of, p.use_holder_cutoff);

    // persona: strict_holder_scope skips cross-holder PersonaContainer and
    // builds an interlocutor profile strictly from holder_id=p.agent_id rows.
    if (p.strict_holder_scope) {
        if (!p.agent_id.empty() && !p.interlocutor.empty()) {
            sqlite3* db = adapter.connection().raw();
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
            if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
                throw persistence::detail::make_sqlite_error(
                    db, "build_working_set: strict persona prepare");
            }
            persistence::StmtHandle h(raw);
            persistence::detail::bind_sv(h.get(), 1, p.tenant_id);
            persistence::detail::bind_sv(h.get(), 2, p.agent_id);
            persistence::detail::bind_sv(h.get(), 3, p.interlocutor);
            persistence::detail::bind_sv(h.get(), 4, effective_as_of);
            std::string s;
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                const std::string pred = persistence::detail::column_text_exact(h.get(), 0);
                const std::string obj = persistence::detail::column_text_exact(h.get(), 1);
                const std::string pol = persistence::detail::column_text_exact(h.get(), 2);
                if (!s.empty()) s += "; ";
                s += retrieval::format_polarity_scope(pred + ": " + obj, pol);
            }
            if (!s.empty()) {
                sections["persona"] = std::move(s);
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
                sqlite3* db = adapter.connection().raw();
                std::vector<std::string> canonical_parties{p.agent_id, p.interlocutor};
                std::sort(canonical_parties.begin(), canonical_parties.end());

                // P2 #6: Reconstruct common_ground membership at effective_as_of from
                // grounding_acts (falling back to common_ground timestamps if no acts exist,
                // or containers fallback only when no common_ground rows exist for this pair).
                std::vector<std::string> candidate_stmt_ids;
                bool has_pair_cg_rows = false;
                if (persistence::detail::table_exists(db, "common_ground")) {
                    const char* cg_rows_sql =
                        "SELECT id, statement_id, status, parties_json, "
                        "       COALESCE(created_at,''), COALESCE(grounded_at,''), "
                        "       COALESCE(expired_at,''), COALESCE(superseded_by,''), "
                        "       COALESCE(updated_at,'') "
                        "FROM common_ground WHERE tenant_id = ?1";
                    sqlite3_stmt* cg_raw = nullptr;
                    if (sqlite3_prepare_v2(db, cg_rows_sql, -1, &cg_raw, nullptr) != SQLITE_OK) {
                        throw persistence::detail::make_sqlite_error(
                            db, "build_working_set: strict common_ground prepare");
                    }
                    persistence::StmtHandle cg_h(cg_raw);
                    persistence::detail::bind_sv(cg_h.get(), 1, p.tenant_id);

                    const bool has_acts_table =
                        persistence::detail::table_exists(db, "grounding_acts");
                    sqlite3_stmt* acts_raw = nullptr;
                    std::optional<persistence::StmtHandle> acts_h;
                    sqlite3_stmt* any_acts_raw = nullptr;
                    std::optional<persistence::StmtHandle> any_acts_h;
                    if (has_acts_table) {
                        if (sqlite3_prepare_v2(
                                db,
                                "SELECT act FROM grounding_acts "
                                "WHERE tenant_id = ?1 AND common_ground_id = ?2 "
                                "  AND starling_ts_key(?3) IS NOT NULL "
                                "  AND starling_ts_key(occurred_at) IS NOT NULL "
                                "  AND starling_ts_key(occurred_at) <= starling_ts_key(?3) "
                                "ORDER BY starling_ts_key(occurred_at) ASC, rowid ASC",
                                -1, &acts_raw, nullptr) != SQLITE_OK) {
                            throw persistence::detail::make_sqlite_error(
                                db, "build_working_set: strict grounding_acts prepare");
                        }
                        acts_h.emplace(acts_raw);
                        if (sqlite3_prepare_v2(
                                db,
                                "SELECT 1 FROM grounding_acts "
                                "WHERE tenant_id = ?1 AND common_ground_id = ?2 LIMIT 1",
                                -1, &any_acts_raw, nullptr) != SQLITE_OK) {
                            throw persistence::detail::make_sqlite_error(
                                db, "build_working_set: strict grounding_acts exists prepare");
                        }
                        any_acts_h.emplace(any_acts_raw);
                    }

                    auto ts_le = [&](std::string_view ts) -> bool {
                        if (ts.empty()) return true;
                        const auto cmp = persistence::try_compare_timestamps(ts, effective_as_of);
                        return cmp.has_value() && *cmp <= 0;
                    };
                    auto ts_gt = [&](std::string_view ts) -> bool {
                        if (ts.empty()) return true;
                        const auto cmp = persistence::try_compare_timestamps(ts, effective_as_of);
                        return cmp.has_value() && *cmp > 0;
                    };

                    while (sqlite3_step(cg_h.get()) == SQLITE_ROW) {
                        const auto col_s = [&](int idx) {
                            return persistence::detail::column_text_exact(cg_h.get(), idx);
                        };
                        const auto parsed_parties =
                            schema::parse_common_ground_parties_json(col_s(3));
                        if (!parsed_parties || *parsed_parties != canonical_parties) {
                            continue;
                        }
                        has_pair_cg_rows = true;
                        const std::string cg_id = col_s(0);
                        const std::string stmt_id = col_s(1);
                        const std::string cur_status = col_s(2);
                        const std::string created_at = col_s(4);
                        const std::string grounded_at = col_s(5);
                        const std::string expired_at = col_s(6);
                        const std::string superseded_by = col_s(7);
                        const std::string updated_at = col_s(8);

                        bool grounded_then = false;
                        if (has_acts_table && acts_h.has_value() && any_acts_h.has_value()) {
                            sqlite3_reset(acts_h->get());
                            sqlite3_clear_bindings(acts_h->get());
                            persistence::detail::bind_sv(acts_h->get(), 1, p.tenant_id);
                            persistence::detail::bind_sv(acts_h->get(), 2, cg_id);
                            persistence::detail::bind_sv(acts_h->get(), 3, effective_as_of);
                            bool saw_act = false;
                            std::string hist_status;
                            bool hist_superseded = false;
                            while (sqlite3_step(acts_h->get()) == SQLITE_ROW) {
                                saw_act = true;
                                const std::string act =
                                    persistence::detail::column_text_exact(acts_h->get(), 0);
                                if (act == "assert") {
                                    hist_status = "asserted_unack";
                                } else if (act == "acknowledge") {
                                    hist_status = "grounded";
                                } else if (act == "repair" || act == "unground") {
                                    hist_status = "suspected_diverge";
                                } else if (act == "withdraw") {
                                    hist_status = "recanted";
                                } else if (act == "expire") {
                                    hist_status = "expired";
                                } else if (act == "supersede") {
                                    hist_superseded = true;
                                }
                            }
                            if (saw_act) {
                                grounded_then = (hist_status == "grounded" && !hist_superseded);
                            } else {
                                sqlite3_reset(any_acts_h->get());
                                sqlite3_clear_bindings(any_acts_h->get());
                                persistence::detail::bind_sv(any_acts_h->get(), 1, p.tenant_id);
                                persistence::detail::bind_sv(any_acts_h->get(), 2, cg_id);
                                const bool any_acts =
                                    (sqlite3_step(any_acts_h->get()) == SQLITE_ROW);
                                if (!any_acts) {
                                    grounded_then = (cur_status == "grounded") &&
                                                    ts_le(created_at) &&
                                                    ts_le(grounded_at) &&
                                                    ts_gt(expired_at) &&
                                                    (superseded_by.empty() || ts_gt(updated_at));
                                }
                            }
                        } else {
                            grounded_then = (cur_status == "grounded") &&
                                            ts_le(created_at) &&
                                            ts_le(grounded_at) &&
                                            ts_gt(expired_at) &&
                                            (superseded_by.empty() || ts_gt(updated_at));
                        }
                        if (grounded_then && !stmt_id.empty()) {
                            candidate_stmt_ids.push_back(stmt_id);
                        }
                    }
                }

                if (!has_pair_cg_rows) {
                    std::string content_json;
                    const char* cg_sql =
                        "SELECT content_json FROM containers "
                        "WHERE tenant_id = ?1 AND holder_id = ?2 AND kind = 'common_ground' "
                        "  AND (created_at IS NULL OR created_at = '' "
                        "       OR (starling_ts_key(?3) IS NOT NULL "
                        "           AND starling_ts_key(created_at) IS NOT NULL "
                        "           AND starling_ts_key(created_at) <= starling_ts_key(?3))) "
                        "LIMIT 1";
                    sqlite3_stmt* raw = nullptr;
                    if (sqlite3_prepare_v2(db, cg_sql, -1, &raw, nullptr) != SQLITE_OK) {
                        throw persistence::detail::make_sqlite_error(
                            db, "build_working_set: strict common_ground container prepare");
                    }
                    persistence::StmtHandle h(raw);
                    persistence::detail::bind_sv(h.get(), 1, p.tenant_id);
                    persistence::detail::bind_sv(h.get(), 2, ref);
                    persistence::detail::bind_sv(h.get(), 3, effective_as_of);
                    if (sqlite3_step(h.get()) == SQLITE_ROW) {
                        content_json = persistence::detail::column_text_exact(h.get(), 0);
                    }
                    if (!content_json.empty()) {
                        const auto j = nlohmann::json::parse(content_json, nullptr, false);
                        if (j.is_object() && j.contains("grounded") && j["grounded"].is_array()) {
                            for (const auto& entry : j["grounded"]) {
                                if (entry.is_string() &&
                                    !entry.get_ref<const std::string&>().empty()) {
                                    candidate_stmt_ids.push_back(entry.get<std::string>());
                                }
                            }
                        }
                    }
                }

                if (!candidate_stmt_ids.empty()) {
                    const char* st_sql =
                        "SELECT subject_id, predicate, object_value, COALESCE(polarity, 'pos') "
                        "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
                    sqlite3_stmt* sraw = nullptr;
                    if (sqlite3_prepare_v2(db, st_sql, -1, &sraw, nullptr) != SQLITE_OK) {
                        throw persistence::detail::make_sqlite_error(
                            db, "build_working_set: strict common_ground stmt prepare");
                    }
                    persistence::StmtHandle sh(sraw);
                    std::unordered_map<std::string, std::unordered_set<std::string>> vis_cache;
                    std::unordered_set<std::string> seen_sids;
                    std::string s;
                    for (const auto& sid : candidate_stmt_ids) {
                        if (!seen_sids.insert(sid).second) continue;
                        if (!tom::common_ground::statement_is_eligible_for_parties(
                                adapter, p.tenant_id, sid, canonical_parties,
                                effective_as_of, p.include_volatile, &vis_cache)) {
                            continue;
                        }
                        sqlite3_reset(sh.get());
                        sqlite3_clear_bindings(sh.get());
                        persistence::detail::bind_sv(sh.get(), 1, sid);
                        persistence::detail::bind_sv(sh.get(), 2, p.tenant_id);
                        if (sqlite3_step(sh.get()) != SQLITE_ROW) continue;
                        auto col_str = [&](int col) {
                            return persistence::detail::column_text_exact(sh.get(), col);
                        };
                        if (!s.empty()) s += "\n";
                        s += "- " + retrieval::format_statement_proposition(
                                        col_str(0), col_str(1), col_str(2), col_str(3));
                    }
                    if (!s.empty()) {
                        sections["common_ground"] = std::move(s);
                    }
                }
            } else {
                const auto cg = neocortex::CommonGroundContainer(adapter).read(
                    adapter.connection(), p.tenant_id, ref);
                if (cg.found && !cg.grounded.empty()) {
                    std::string s;
                    for (const auto& g : cg.grounded) {
                        if (!s.empty()) s += "\n";
                        s += "- " + g;
                    }
                    sections["common_ground"] = std::move(s);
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
            for (auto& h : raw_hits) {
                if (h.row.object_kind == "statement" ||
                    h.row.provenance == "tom_inferred") {
                    continue;
                }
                hits.push_back(std::move(h));
                if (static_cast<int>(hits.size()) >= p.recall_k) break;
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
            effective_as_of, p.include_volatile);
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

    ContextBlock cb = assemble(sections, p.token_budget);
    if (p.strict_holder_scope && !p.interlocutor.empty()) {
        for (auto& b : cb.blocks) {
            if (b.label == "persona") {
                b.title = "## About " + p.interlocutor;
            }
        }
    }
    return cb;
}

}  // namespace starling::hippocampus
