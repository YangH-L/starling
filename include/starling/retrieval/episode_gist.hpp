#pragma once
#include "starling/persistence/sqlite_adapter.hpp"
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
namespace starling::retrieval {
struct EpisodeGist {
    std::string id, tenant_id, episode_id, text, created_at;
    std::vector<std::string> source_engrams, visible_to;
    std::string scope_id, status, anchor_turn_id;
};
class EpisodeGistStore {
public:
    explicit EpisodeGistStore(persistence::SqliteAdapter& adapter): adapter_(adapter) {}
    EpisodeGistStore(const EpisodeGistStore&) = default;
    EpisodeGistStore(EpisodeGistStore&&) noexcept = default;
    EpisodeGistStore& operator=(const EpisodeGistStore&) = delete;
    EpisodeGistStore& operator=(EpisodeGistStore&&) = delete;
    ~EpisodeGistStore() = default;
    void put(const EpisodeGist& gist);
    [[nodiscard]] std::vector<EpisodeGist> visible(std::string_view tenant,
                                                   std::string_view observer,
                                                   std::string_view as_of) const;

    [[nodiscard]] std::vector<EpisodeGist> visible(std::string_view tenant,const std::vector<std::string>& audience,
                                     std::string_view as_of) const;

   private:
    std::reference_wrapper<persistence::SqliteAdapter> adapter_;
};
// Untagged legacy cards are conservatively treated as planned/attempted.
std::string episode_gist_status(std::string_view text);
void validate_episode_gist_status(std::string_view text, std::string_view source_text);
struct ScoredEpisodeGist { EpisodeGist gist; double score = 0.0; };
std::vector<ScoredEpisodeGist> rank_episode_gists_scored(std::vector<EpisodeGist> gists,
                                                         std::string_view query, std::size_t top_k=10);
std::vector<EpisodeGist> rank_episode_gists(std::vector<EpisodeGist> gists,
                                          std::string_view query, std::size_t top_k=10);
std::string render_episode_gist(const EpisodeGist& gist);
struct BalancedSentences { std::string left, right; };
// Full sentence/newline prefixes only. Fails explicitly when no nonempty pair
// can satisfy the byte tolerance; never slices a UTF-8 code point or a sentence.
BalancedSentences balance_sentences(std::string_view left, std::string_view right,
                                     std::size_t cap, std::size_t tolerance=256);
}
