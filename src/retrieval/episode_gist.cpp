#include "starling/retrieval/episode_gist.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>
#include <span>
#include <regex>
#include <map>
#include <set>
#include <cmath>
#include <cctype>
namespace starling::retrieval {
namespace {
using persistence::StmtHandle;
using persistence::detail::bind_sv;
StmtHandle prepare(sqlite3* database, const char* sql) {
    sqlite3_stmt* raw=nullptr;
    if (sqlite3_prepare_v2(database, sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw persistence::detail::make_sqlite_error(database, "episode gist prepare");
    }
    return StmtHandle(raw);
}
std::string column(sqlite3_stmt* statement, int column_index) {
    const auto* bytes = sqlite3_column_text(statement, column_index);
    if (bytes == nullptr) {
        return {};
    }
    const std::span text_bytes(
        bytes, static_cast<std::size_t>(sqlite3_column_bytes(statement, column_index)));
    return {text_bytes.begin(), text_bytes.end()};
}
std::vector<std::size_t> boundaries(std::string_view text, std::size_t cap) {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < text.size() && i < cap; ++i) {
        std::size_t end=0;
        if (text[i] == '\n' || ((text[i] == '.' || text[i] == '!' || text[i] == '?') &&
                                (i + 1 == text.size() || text[i + 1] == ' ' ||
                                 text[i + 1] == '\n' || text[i + 1] == '\r'))) {
            end = i + 1;
        } else if (text.substr(i, 3) == "。" || text.substr(i, 3) == "！" ||
                   text.substr(i, 3) == "？") {
            end = i + 3;
        }
        if ((end != 0U) && end <= cap) {
            out.push_back(end);
        }
    }
    return out;
}
}

namespace {
std::string lowercase(std::string_view text) {
    std::string lowered(text);
    for (char& character : lowered) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + 32);
        }
    }
    return lowered;
}
std::map<std::string,double> terms(std::string_view text) {
    std::map<std::string,double> out;
    std::string token;
    auto flush=[&] {if(!token.empty()) {++out[token];token.clear();}};
    for (const char character : lowercase(text)) {
        const auto byte = static_cast<unsigned char>(character);
        if (std::isalnum(byte) != 0 || byte >= 128) {
            token += character;
        } else {
            flush();
        }
    }
    flush();return out;
}
}
std::string episode_gist_status(std::string_view text) {
    const auto lowered = lowercase(text);
    const bool completed = lowered.find("[completed]") != std::string::npos;
    const bool pending = lowered.find("[planned]") != std::string::npos ||
                         lowered.find("[attempted]") != std::string::npos ||
                         lowered.find("[planned/attempted]") != std::string::npos;
    if (completed && pending) {
        throw std::invalid_argument("contradictory gist status tags");
    }
    return completed?"COMPLETED":"PLANNED/ATTEMPTED";
}
void validate_episode_gist_status(std::string_view text,std::string_view source_text) {
    if (episode_gist_status(text) != "COMPLETED") {
        return;
    }
    const auto source=lowercase(source_text);
    const std::regex pending(R"(\b(not|never|unable|failed|pending|planned|attempted|will|would|could|should|might|plan|planning|intend|intends|try|trying|attempt)\b)");
    const std::regex done(R"(\b(completed|finished|done|succeeded)\b)");
    if (std::regex_search(source, pending) || !std::regex_search(source, done)) {
        throw std::invalid_argument("completed gist requires explicit non-negated source completion");
    }
}
std::vector<EpisodeGist> rank_episode_gists(std::vector<EpisodeGist> gists,
                                         std::string_view query,std::size_t top_k) {
    const auto query_terms = terms(query);
    if (query_terms.empty() || top_k == 0 || gists.empty()) {
        return {};
    }
    std::vector<std::map<std::string,double>> docs;
    std::map<std::string, double> document_frequency;
    std::vector<double> lengths;
    double avg=0;
    for(const auto& gist:gists) {
        auto document_terms = terms(gist.text);
        double len = 0;
        for (const auto& [word, count] : document_terms) {
            ++document_frequency[word];
            len += count;
        }
        avg += len;
        lengths.push_back(len);
        docs.push_back(std::move(document_terms));
    }
    avg=std::max(1.0,avg/static_cast<double>(gists.size()));
    struct Hit {std::size_t index;double score;};
    std::vector<Hit> hits;
    for(std::size_t i=0;i<docs.size();++i) {
        double score=0;
        for (const auto& [word, count] : query_terms) {
            (void)count;
            const auto match = docs[i].find(word);
            if (match == docs[i].end()) {
                continue;
            }
            const double term_frequency = match->second;
            const double idf =
                std::log(1 + (static_cast<double>(gists.size()) - document_frequency[word] + 0.5) /
                                 (document_frequency[word] + 0.5));
            score += idf * term_frequency * 2.2 /
                     (term_frequency + 1.2 * (0.25 + 0.75 * lengths[i] / avg));
        }
        if (score > 0) {
            hits.push_back({i, score});
        }
    }
    const auto hit_count = std::min(top_k, hits.size());
    std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(hit_count),
                      hits.end(), [&](const Hit& left, const Hit& right) {
                          if (left.score != right.score) {
                              return left.score > right.score;
                          }
                          return gists[left.index].id < gists[right.index].id;
                      });
    std::vector<EpisodeGist> out;
    for (std::size_t i = 0; i < hit_count; ++i) {
        out.push_back(std::move(gists[hits[i].index]));
    }
    return out;
}
void EpisodeGistStore::put(const EpisodeGist& gist) {
    if (gist.id.empty() || gist.tenant_id.empty() || gist.episode_id.empty() || gist.text.empty() ||
        gist.created_at.empty() || gist.source_engrams.empty() || gist.visible_to.empty() ||
        std::any_of(gist.source_engrams.begin(), gist.source_engrams.end(),
                    [](const auto& source_id) { return source_id.empty(); }) ||
        std::any_of(gist.visible_to.begin(), gist.visible_to.end(),
                    [](const auto& reader) { return reader.empty() || reader == "*"; })) {
        throw std::invalid_argument("gist requires tenant, sources, explicit ACL and timestamp");
    }
    auto* database = adapter_.get().connection().raw();
    std::string status_sources;
    for (const auto& engram_id : gist.source_engrams) {
        auto statement = prepare(
            database,
            "SELECT payload_inline FROM engrams WHERE tenant_id=? AND id=? AND erased_at IS NULL "
            "AND retention_mode='audit_retain' AND created_at<=?");
        bind_sv(statement.get(), 1, gist.tenant_id);
        bind_sv(statement.get(), 2, engram_id);
        bind_sv(statement.get(), 3, gist.created_at);
        if (sqlite3_step(statement.get()) != SQLITE_ROW) {
            throw std::invalid_argument("gist source not retained");
        }
        status_sources += column(statement.get(), 0) + "\n";
    }
    validate_episode_gist_status(gist.text, status_sources);
    auto statement = prepare(
        database,
        "INSERT INTO left_episode_gists "
        "(tenant_id,id,episode_id,text,source_engrams,visible_to,created_at) VALUES(?,?,?,?,?,?,?) "
        "ON CONFLICT(tenant_id,id) DO NOTHING");
    const auto sources = nlohmann::json(gist.source_engrams).dump();
    const auto acl = nlohmann::json(gist.visible_to).dump();
    bind_sv(statement.get(), 1, gist.tenant_id);
    bind_sv(statement.get(), 2, gist.id);
    bind_sv(statement.get(), 3, gist.episode_id);
    bind_sv(statement.get(), 4, gist.text);
    bind_sv(statement.get(), 5, sources);
    bind_sv(statement.get(), 6, acl);
    bind_sv(statement.get(), 7, gist.created_at);
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        throw persistence::detail::make_sqlite_error(database, "gist put");
    }
    auto existing = prepare(database,
                            "SELECT episode_id,text,source_engrams,visible_to,created_at "
                            "FROM left_episode_gists WHERE tenant_id=? AND id=?");
    bind_sv(existing.get(), 1, gist.tenant_id);
    bind_sv(existing.get(), 2, gist.id);
    if (sqlite3_step(existing.get()) != SQLITE_ROW ||
        column(existing.get(), 0) != gist.episode_id || column(existing.get(), 1) != gist.text ||
        column(existing.get(), 2) != sources || column(existing.get(), 3) != acl ||
        column(existing.get(), 4) != gist.created_at) {
        throw std::invalid_argument("gist idempotency conflict");
    }
}
std::vector<EpisodeGist> EpisodeGistStore::visible(
    std::string_view tenant,std::string_view observer,std::string_view as_of) const {
    if (tenant.empty() || observer.empty() || as_of.empty()) {
        throw std::invalid_argument("explicit gist scope required");
    }
    cognizer::KnowledgeFrontier frontier(adapter_.get());
    const auto allowed=frontier.visible_engrams_at(tenant,observer,as_of);
    auto* database = adapter_.get().connection().raw();
    auto statement =
        prepare(database,
                "SELECT id,episode_id,text,source_engrams,visible_to,created_at "
                "FROM left_episode_gists g WHERE tenant_id=?1 AND created_at<=?2 "
                "AND EXISTS(SELECT 1 FROM json_each(g.visible_to) WHERE type='text' AND value=?3) "
                "ORDER BY created_at,id");
    bind_sv(statement.get(), 1, tenant);
    bind_sv(statement.get(), 2, as_of);
    bind_sv(statement.get(), 3, observer);
    std::vector<EpisodeGist> out;
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(statement.get())) == SQLITE_ROW) {
        EpisodeGist gist;
        gist.id = column(statement.get(), 0);
        gist.tenant_id = tenant;
        gist.episode_id = column(statement.get(), 1);
        gist.text = column(statement.get(), 2);
        gist.source_engrams =
            nlohmann::json::parse(column(statement.get(), 3)).get<std::vector<std::string>>();
        gist.visible_to =
            nlohmann::json::parse(column(statement.get(), 4)).get<std::vector<std::string>>();
        gist.created_at = column(statement.get(), 5);
        bool is_visible = !gist.source_engrams.empty();
        std::string status_sources;
        for (const auto& engram_id : gist.source_engrams) {
            if (!allowed.contains(engram_id)) {
                is_visible = false;
                break;
            }
            auto source = prepare(database,
                                  "SELECT payload_inline FROM engrams WHERE tenant_id=? AND id=? "
                                  "AND erased_at IS NULL "
                                  "AND retention_mode='audit_retain' AND created_at<=?");
            bind_sv(source.get(), 1, tenant);
            bind_sv(source.get(), 2, engram_id);
            bind_sv(source.get(), 3, as_of);
            if (sqlite3_step(source.get()) != SQLITE_ROW) {
                is_visible = false;
                break;
            }
            status_sources+=column(source.get(),0)+"\n";
        }
        if (is_visible) {
            try {
                validate_episode_gist_status(gist.text, status_sources);
            } catch (const std::invalid_argument&) {
                continue;
            }
            out.push_back(std::move(gist));
        }
    }
    if (step_result != SQLITE_DONE) {
        throw persistence::detail::make_sqlite_error(database, "gist visible");
    }
    return out;
}
std::string render_episode_gist(const EpisodeGist& gist) {
    // JSON escaping prevents injected labels/newlines and retains provenance.
    return "[EPISODE_GIST] [" + episode_gist_status(gist.text) + "] [" + gist.created_at + "] " +
           nlohmann::json(gist.text).dump() + " {sources " +
           nlohmann::json(gist.source_engrams).dump() + "}";
}
BalancedSentences balance_sentences(std::string_view left, std::string_view right, std::size_t cap,
                                    std::size_t tolerance) {
    if (tolerance > 256) {
        throw std::invalid_argument("sentence byte tolerance exceeds 256B");
    }
    auto left_boundaries = boundaries(left, cap);
    auto right_boundaries = boundaries(right, cap);
    while (!left_boundaries.empty() && !right_boundaries.empty()) {
        const auto left_end = left_boundaries.back();
        const auto right_end = right_boundaries.back();
        if ((left_end > right_end ? left_end - right_end : right_end - left_end) <= tolerance) {
            return {std::string(left.substr(0, left_end)), std::string(right.substr(0, right_end))};
        }
        if (left_end > right_end) {
            left_boundaries.pop_back();
        } else {
            right_boundaries.pop_back();
        }
    }
    throw std::invalid_argument("no nonempty sentence-aligned equal-byte pair");
}
}
