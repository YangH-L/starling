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
#include "starling/prospective/commitment_engine.hpp"
#include "starling/schema/common_ground_scope.hpp"

namespace starling::hippocampus {

namespace {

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
                "SELECT predicate, object_value FROM statements "
                "WHERE tenant_id = ?1 AND holder_id = ?2 AND subject_id = ?3 "
                "  AND object_kind <> 'statement' "
                "  AND provenance <> 'tom_inferred' ") +
                state_clause +
                "  AND review_status = 'approved' "
                "  AND (observed_at IS NULL OR observed_at = '' "
                "       OR CASE WHEN julianday(observed_at) IS NOT NULL AND julianday(?4) IS NOT NULL "
                "               THEN julianday(observed_at) <= julianday(?4) "
                "               ELSE observed_at <= ?4 END) "
                "  AND (valid_from IS NULL OR valid_from = '' "
                "       OR CASE WHEN julianday(valid_from) IS NOT NULL AND julianday(?4) IS NOT NULL "
                "               THEN julianday(valid_from) <= julianday(?4) "
                "               ELSE valid_from <= ?4 END) "
                "  AND (valid_to IS NULL OR valid_to = '' "
                "       OR CASE WHEN julianday(valid_to) IS NOT NULL AND julianday(?4) IS NOT NULL "
                "               THEN julianday(valid_to) > julianday(?4) "
                "               ELSE valid_to > ?4 END) "
                "ORDER BY salience DESC, observed_at DESC LIMIT 10";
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
                const auto* pred_raw = reinterpret_cast<const char*>(
                    sqlite3_column_text(h.get(), 0));
                const auto* obj_raw = reinterpret_cast<const char*>(
                    sqlite3_column_text(h.get(), 1));
                const std::string pred = pred_raw != nullptr ? pred_raw : "";
                const std::string obj = obj_raw != nullptr ? obj_raw : "";
                if (!s.empty()) s += "; ";
                s += pred + ": " + obj;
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
                            "SELECT subject_id, predicate, object_value, COALESCE(perceived_by_json,'[]') "
                            "FROM statements "
                            "WHERE id = ?1 AND tenant_id = ?2 "
                            "  AND consolidation_state <> 'forgotten' "
                            "  AND review_status NOT IN ('rejected','pending_review') "
                            "  AND (observed_at IS NULL OR observed_at = '' "
                            "       OR CASE WHEN julianday(observed_at) IS NOT NULL AND julianday(?3) IS NOT NULL "
                            "               THEN julianday(observed_at) <= julianday(?3) "
                            "               ELSE observed_at <= ?3 END) "
                            "  AND (valid_from IS NULL OR valid_from = '' "
                            "       OR CASE WHEN julianday(valid_from) IS NOT NULL AND julianday(?3) IS NOT NULL "
                            "               THEN julianday(valid_from) <= julianday(?3) "
                            "               ELSE valid_from <= ?3 END) "
                            "  AND (valid_to IS NULL OR valid_to = '' "
                            "       OR CASE WHEN julianday(valid_to) IS NOT NULL AND julianday(?3) IS NOT NULL "
                            "               THEN julianday(valid_to) > julianday(?3) "
                            "               ELSE valid_to > ?3 END) "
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
                                const auto* txt = reinterpret_cast<const char*>(
                                    sqlite3_column_text(sh.get(), col));
                                return txt != nullptr ? std::string(txt) : std::string();
                            };
                            const std::string perceived = col_str(3);
                            if (!json_array_contains(perceived, p.agent_id) ||
                                !json_array_contains(perceived, p.interlocutor)) {
                                continue;
                            }
                            if (!s.empty()) s += "\n";
                            s += "- " + col_str(0) + " " + col_str(1) + " " + col_str(2);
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
                s += "- " + h.row.subject_id + " " + h.row.predicate + " " + h.row.object_value;
            }
            sections["relevant_memories"] = std::move(s);
        }
    }

    // pending_commitments ← 前瞻环;fired → ⚠ DUE(B3 提醒闭环)。
    {
        const auto pend = prospective::CommitmentEngine(adapter).pending(
            adapter.connection(), p.tenant_id, p.agent_id, p.interlocutor);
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
