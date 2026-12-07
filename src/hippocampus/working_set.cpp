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

namespace starling::hippocampus {

namespace {

bool any_evidence_erased(sqlite3* db,
                         std::string_view tenant_id,
                         std::string_view evidence_json) {
    if (evidence_json.empty()) return false;
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, false);
    if (!refs.is_array()) return false;
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM engrams WHERE tenant_id = ?1 AND id = ?2 AND erased_at IS NOT NULL LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    persistence::StmtHandle h(raw);
    for (const auto& item : refs) {
        if (!item.is_object()) continue;
        std::string engram_id;
        if (const auto it = item.find("engram_ref"); it != item.end() && it->is_string()) {
            engram_id = it->get_ref<const std::string&>();
        } else if (const auto it2 = item.find("engram_id"); it2 != item.end() && it2->is_string()) {
            engram_id = it2->get_ref<const std::string&>();
        }
        if (engram_id.empty()) continue;
        sqlite3_reset(h.get());
        sqlite3_clear_bindings(h.get());
        persistence::detail::bind_sv(h.get(), 1, tenant_id);
        persistence::detail::bind_sv(h.get(), 2, engram_id);
        if (sqlite3_step(h.get()) == SQLITE_ROW) return true;
    }
    return false;
}

bool json_array_contains(const std::string& json_arr, std::string_view target) {
    const auto parsed = nlohmann::json::parse(json_arr, nullptr, false);
    if (!parsed.is_array()) return false;
    for (const auto& item : parsed) {
        if (item.is_string() && item.get_ref<const std::string&>() == target) return true;
    }
    return false;
}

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
        const auto norm = extractor::normalize_explicit_utc_time(p.as_of);
        if (!norm) {
            throw std::invalid_argument("build_working_set: invalid as_of timestamp");
        }
        effective_as_of = *norm;
    } else {
        effective_as_of = persistence::detail::iso8601_utc(std::chrono::system_clock::now());
    }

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
                std::string content_json;
                {
                    const char* cg_sql =
                        "SELECT content_json FROM containers "
                        "WHERE tenant_id = ?1 AND holder_id = ?2 AND kind = 'common_ground' LIMIT 1";
                    sqlite3_stmt* raw = nullptr;
                    if (sqlite3_prepare_v2(db, cg_sql, -1, &raw, nullptr) != SQLITE_OK) {
                        throw persistence::detail::make_sqlite_error(
                            db, "build_working_set: strict common_ground container prepare");
                    }
                    persistence::StmtHandle h(raw);
                    persistence::detail::bind_sv(h.get(), 1, p.tenant_id);
                    persistence::detail::bind_sv(h.get(), 2, ref);
                    if (sqlite3_step(h.get()) == SQLITE_ROW) {
                        const auto* txt = reinterpret_cast<const char*>(
                            sqlite3_column_text(h.get(), 0));
                        content_json = txt != nullptr ? txt : "";
                    }
                }
                if (!content_json.empty()) {
                    const auto j = nlohmann::json::parse(content_json, nullptr, false);
                    if (j.is_object() && j.contains("grounded") && j["grounded"].is_array()) {
                        const char* st_sql =
                            "SELECT subject_id, predicate, object_value, COALESCE(perceived_by_json,'[]'), "
                            "       polarity, COALESCE(evidence_json,'[]') "
                            "FROM statements "
                            "WHERE id = ?1 AND tenant_id = ?2 "
                            "  AND consolidation_state <> 'forgotten' "
                            "  AND review_status NOT IN ('rejected','pending_review') "
                            "  AND starling_ts_key(?3) IS NOT NULL "
                            "  AND (observed_at IS NULL OR observed_at = '' "
                            "       OR (starling_ts_key(observed_at) IS NOT NULL AND starling_ts_key(observed_at) <= starling_ts_key(?3))) "
                            "  AND (valid_from IS NULL OR valid_from = '' "
                            "       OR (starling_ts_key(valid_from) IS NOT NULL AND starling_ts_key(valid_from) <= starling_ts_key(?3))) "
                            "  AND (valid_to IS NULL OR valid_to = '' "
                            "       OR (starling_ts_key(valid_to) IS NOT NULL AND starling_ts_key(valid_to) > starling_ts_key(?3))) "
                            "LIMIT 1";
                        sqlite3_stmt* sraw = nullptr;
                        if (sqlite3_prepare_v2(db, st_sql, -1, &sraw, nullptr) != SQLITE_OK) {
                            throw persistence::detail::make_sqlite_error(
                                db, "build_working_set: strict common_ground stmt prepare");
                        }
                        persistence::StmtHandle sh(sraw);
                        std::string s;
                        for (const auto& entry : j["grounded"]) {
                            if (!entry.is_string()) continue;
                            const std::string& sid = entry.get_ref<const std::string&>();
                            sqlite3_reset(sh.get());
                            sqlite3_clear_bindings(sh.get());
                            persistence::detail::bind_sv(sh.get(), 1, sid);
                            persistence::detail::bind_sv(sh.get(), 2, p.tenant_id);
                            persistence::detail::bind_sv(sh.get(), 3, effective_as_of);
                            if (sqlite3_step(sh.get()) != SQLITE_ROW) continue;
                            auto col_str = [&](int col) {
                                return persistence::detail::column_text_exact(sh.get(), col);
                            };
                            const std::string perceived = col_str(3);
                            if (!json_array_contains(perceived, p.agent_id) ||
                                !json_array_contains(perceived, p.interlocutor)) {
                                continue;
                            }
                            if (any_evidence_erased(db, p.tenant_id, col_str(5))) {
                                continue;
                            }
                            if (!s.empty()) s += "\n";
                            s += "- " + retrieval::format_statement_proposition(
                                            col_str(0), col_str(1), col_str(2), col_str(4));
                        }
                        if (!s.empty()) {
                            sections["common_ground"] = std::move(s);
                        }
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
            adapter.connection(), p.tenant_id, p.agent_id, p.interlocutor, effective_as_of);
        if (!pend.empty()) {
            std::string s;
            for (const auto& c : pend) {
                if (!s.empty()) s += "\n";
                s += "- ";
                if (c.fired) s += "⚠ DUE: ";
                s += c.subject_id + " " + c.predicate + " " + c.object_value;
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
