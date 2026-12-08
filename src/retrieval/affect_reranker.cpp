#include "starling/retrieval/affect_reranker.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/retrieval/claim_evidence.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <limits>

namespace starling::retrieval {

namespace {
bool parse_decimal_int(std::string_view text, std::size_t& pos, int& out_value) {
    while (pos < text.size() &&
           std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
        ++pos;
    }
    if (pos >= text.size()) {
        return false;
    }
    bool negative = false;
    if (text[pos] == '-') {
        negative = true;
        ++pos;
    } else if (text[pos] == '+') {
        ++pos;
    }
    if (pos >= text.size() ||
        std::isdigit(static_cast<unsigned char>(text[pos])) == 0) {
        return false;
    }
    std::int64_t acc = 0;
    const std::int64_t limit =
        static_cast<std::int64_t>(std::numeric_limits<int>::max()) + (negative ? 1 : 0);
    while (pos < text.size() &&
           std::isdigit(static_cast<unsigned char>(text[pos])) != 0) {
        const int digit = text[pos] - '0';
        if (acc <= limit) {
            acc = (acc * 10) + digit;
        }
        ++pos;
    }
    if (acc > limit) {
        return false;
    }
    out_value = static_cast<int>(negative ? -acc : acc);
    return true;
}

bool consume_literal_char(std::string_view text, std::size_t& pos, char expected) {
    if (pos >= text.size() || text[pos] != expected) {
        return false;
    }
    ++pos;
    return true;
}

double parse_iso_epoch(std::string_view iso) {
    if (iso.empty()) { return 0.0; }
    const auto key = persistence::canonical_utc_timestamp_key(iso);
    std::string normalized;
    std::string_view src = iso;
    if (key.has_value()) {
        normalized = *key;
        src = normalized;
    }
    std::tm utc_tm{};
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    std::size_t pos = 0;
    if (!parse_decimal_int(src, pos, year) ||
        !consume_literal_char(src, pos, '-') ||
        !parse_decimal_int(src, pos, month) ||
        !consume_literal_char(src, pos, '-') ||
        !parse_decimal_int(src, pos, day) ||
        !consume_literal_char(src, pos, 'T') ||
        !parse_decimal_int(src, pos, hour) ||
        !consume_literal_char(src, pos, ':') ||
        !parse_decimal_int(src, pos, minute) ||
        !consume_literal_char(src, pos, ':') ||
        !parse_decimal_int(src, pos, second)) {
        return 0.0;
    }
    utc_tm.tm_year = year - 1900;
    utc_tm.tm_mon = month - 1;
    utc_tm.tm_mday = day;
    utc_tm.tm_hour = hour;
    utc_tm.tm_min = minute;
    utc_tm.tm_sec = second;
    auto secs = static_cast<double>(timegm(&utc_tm));
    if (key.has_value() && key->size() == 30 && (*key)[19] == '.') {
        double frac = 0.0;
        double scale = 0.1;
        for (std::size_t i = 20; i < 29; ++i) {
            frac += static_cast<double>((*key)[i] - '0') * scale;
            scale *= 0.1;
        }
        secs += frac;
    }
    return secs;
}
double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }
}  // namespace

double recency_factor(std::string_view observed_at_iso, std::string_view as_of_iso) {
    const double dt = parse_iso_epoch(as_of_iso) - parse_iso_epoch(observed_at_iso);
    if (dt <= 0.0) { return 1.0; }
    return std::exp(-dt / (30.0 * 86400.0));
}

double activation_level(double activation) { return clamp01(activation); }

double temporal_distance_penalty(const StatementRow& row, std::string_view as_of_iso) {
    if (row.valid_to.empty()) { return 0.0; }
    if (const auto cmp = persistence::try_compare_timestamps(row.valid_to, as_of_iso)) {
        return *cmp <= 0 ? 0.3 : 0.0;
    }
    return parse_iso_epoch(row.valid_to) <= parse_iso_epoch(as_of_iso) ? 0.3 : 0.0;
}

double affect_consistency(std::string_view affect_json,
                          const affect::AffectVector& querier) {
    const affect::AffectVector c = affect::parse_affect_json(affect_json);
    const double l1 = std::abs(double(c.valence)   - double(querier.valence))
                    + std::abs(double(c.arousal)   - double(querier.arousal))
                    + std::abs(double(c.dominance) - double(querier.dominance))
                    + std::abs(double(c.novelty)   - double(querier.novelty))
                    + std::abs(double(c.stakes)    - double(querier.stakes));
    const double sim = clamp01(1.0 - l1 / 5.0);
    return 0.5 + 0.5 * sim;
}

std::vector<ScoreRow> rerank(std::vector<RerankCandidate>& cands,
                             const QuerierAffectState& querier,
                             std::string_view as_of_iso) {
    std::vector<ScoreRow> breakdown;
    breakdown.reserve(cands.size());
    std::vector<std::pair<double, std::size_t>> order;
    order.reserve(cands.size());
    for (std::size_t i = 0; i < cands.size(); ++i) {
        const auto& c = cands[i];
        ScoreRow s;
        s.statement_id       = c.row.id;
        s.base               = c.base_relevance;
        std::string recency_time = c.row.observed_at;
        if (!c.row.semantic_claim_json.empty()) {
            const auto claim = parse_claim_evidence(c.row);
            if (claim.is_object()) {
                const auto event = claim.value("event_time", nlohmann::json());
                if (event.is_object() && event.contains("start") && event["start"].is_string()) {
                    recency_time = event["start"].get<std::string>();
                } else if (claim.contains("source_time") && claim["source_time"].is_string()) {
                    recency_time = claim["source_time"].get<std::string>();
}
            }
        }
        s.recency            = recency_factor(recency_time, as_of_iso);
        s.salience           = clamp01(c.salience);
        s.activation         = activation_level(c.activation);
        s.affect_consistency = affect_consistency(c.row.affect_json, querier.affect);
        s.temporal_penalty   = temporal_distance_penalty(c.row, as_of_iso);
        s.final_score = s.base * (1 + 0.3 * s.recency) * (1 + 0.4 * s.salience)
                      * (1 + 0.3 * s.activation) * s.affect_consistency
                      * (1 - s.temporal_penalty);
        breakdown.push_back(std::move(s));
        order.emplace_back(breakdown.back().final_score, i);
    }
    std::sort(order.begin(), order.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<RerankCandidate> sorted_c; sorted_c.reserve(cands.size());
    std::vector<ScoreRow> sorted_b; sorted_b.reserve(breakdown.size());
    for (const auto& [score, idx] : order) {
        sorted_c.push_back(std::move(cands[idx]));
        sorted_b.push_back(std::move(breakdown[idx]));
    }
    cands = std::move(sorted_c);
    return sorted_b;
}

}  // namespace starling::retrieval
