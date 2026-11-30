#include "starling/retrieval/state_chain.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include <algorithm>
#include <sstream>
#include <nlohmann/json.hpp>
#include "starling/cognizer/knowledge_frontier.hpp"
#include <cmath>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <span>
#include <tuple>
namespace starling::retrieval {
namespace {
std::string lower(std::string text) {
    for (char& character : text) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + 32);
        }
    }
    return text;
}
bool matches(const std::string& text, const char* pattern) {
    return std::regex_search(text, std::regex(pattern));
}
struct Scalar { std::string dimension,key; double number=0; bool numeric=false; };
Scalar scalar(const std::string& value) {
    auto normalized = lower(value);
    normalized =
        std::regex_replace(normalized, std::regex(R"(([0-9]),(?=[0-9]{3}(?:[^0-9]|$)))"), "$1");
    Scalar out;
    out.key = normalized;
    if (matches(
            normalized,
            R"(\b(serial|primary key|not null|varchar|integer|boolean|timestamp|foreign key)\b|[=])")) {
        return out;
    }
    std::smatch match;
    if (std::regex_search(normalized, match, std::regex(R"(-?[0-9]+(?:\.[0-9]+)?)"))) {
        out.number = std::stod(match.str());
        out.numeric = true;
    }
    if (!out.numeric) {
        return out;
    }
    if (matches(normalized, R"([$]|€|£|¥|\b(usd|eur|gbp|thb|vnd|dollar|baht|dong))")) {
        out.dimension="currency:USD";
        if (matches(normalized, R"(€|\beur\b)")) {
            out.dimension = "currency:EUR";
        }
        if (matches(normalized, R"(£|\bgbp\b)")) {
            out.dimension = "currency:GBP";
        }
        if (matches(normalized, R"(¥|\bcny\b)")) {
            out.dimension = "currency:CNY";
        }
        if (matches(normalized, R"(\b(thb|baht)\b)")) {
            out.dimension = "currency:THB";
        }
        if (matches(normalized, R"(\b(vnd|dong)\b)")) {
            out.dimension = "currency:VND";
        }
    } else if (normalized.find('%') != std::string::npos) {
        out.dimension = "percentage";
    } else if (matches(normalized, R"(\b[0-9.]+\s*(kb|mb|gb|tb|bytes?)\b)")) {
        out.dimension="memory_storage";
        for (const auto& [unit, factor] : std::map<std::string, double>{
                 {"kb", 1024}, {"mb", 1048576}, {"gb", 1073741824.0}, {"tb", 1099511627776.0}}) {
            if (normalized.find(unit) != std::string::npos) {
                out.number *= factor;
            }
        }
    } else if (matches(normalized, R"(\b(years?\s+old|yo|yrs?\s+old)\b)")) {
        out.dimension = "age";
    } else if (matches(normalized, R"(^[0-9]{1,2}(:[0-9]{2})?\s*(am|pm)$)")) {
        out.dimension = "clock_time";
        out.numeric = false;
    } else if (
        matches(
            normalized,
            R"(\b(january|february|march|april|may|june|july|august|september|october|november|december|jan|feb|mar|apr|jun|jul|aug|sep|sept|oct|nov|dec)\b|\b20[0-9]{2}-[0-9]{2}-[0-9]{2}\b|\bq[1-4]\b)")) {
        out.dimension = "date_or_period";
        out.numeric = false;
    } else if (matches(normalized,
                       R"(\b[0-9.]+\s*(mg|g|grams?|kg|kilograms?|lbs?|pounds?|oz)\b)")) {
        out.dimension="weight_mass";
        if (matches(normalized, R"(\b(kg|kilograms?)\b)")) {
            out.number *= 1000;
        } else if (matches(normalized, R"(\b(mg)\b)")) {
            out.number /= 1000;
        } else if (matches(normalized, R"(\b(lbs?|pounds?)\b)")) {
            out.number *= 453.59237;
        } else if (matches(normalized, R"(\boz\b)")) {
            out.number *= 28.349523;
        }
    } else if (
        matches(
            normalized,
            R"(^[0-9.]+\s*(ms|milliseconds?|s|sec|seconds?|min|minutes?|h|hr|hours?|days?|weeks?|months?)\b)")) {
        out.dimension="duration";
        if (matches(normalized, R"((hours?|hr|h)\b)")) {
            out.number *= 3600;
        } else if (matches(normalized, R"((minutes?|min)\b)")) {
            out.number *= 60;
        } else if (matches(normalized, R"((days?)\b)")) {
            out.number *= 86400;
        } else if (matches(normalized, R"((weeks?)\b)")) {
            out.number *= 604800;
        } else if (matches(normalized, R"((months?)\b)")) {
            out.dimension = "duration_calendar_month";
        } else if (matches(normalized, R"((ms|milliseconds?)\b)")) {
            out.number /= 1000;
        }
    } else if (matches(normalized, R"(\b(celsius|fahrenheit|kelvin|degrees)\b|°[cf])")) {
        out.dimension = matches(normalized, R"(fahrenheit|°f)")
                            ? "temperature:F"
                            : (normalized.find("kelvin") != std::string::npos ? "temperature:K"
                                                                              : "temperature:C");
    } else if (matches(normalized, R"(^(v|version\s*)?[0-9]+\.[0-9]+(\.[0-9]+)*$)")) {
        out.dimension="version";out.numeric=false;
    } else if (
        matches(
            normalized,
            R"(\b(times?\s+a\s+(day|week|month|year)|daily|weekly|monthly|annually|per\s+(day|week|month|year))\b)")) {
        out.dimension="frequency";out.numeric=false;
    }
    auto key = normalized;
    key=std::regex_replace(key,std::regex(R"(^(a |an |the |version\s*|v(?=[0-9])))"),"");
    key=std::regex_replace(key,std::regex(R"(\s+years?\s+old$)"),"");
    out.key=out.numeric&&!out.dimension.empty()?std::to_string(out.number):key;
    return out;
}
bool generic(const std::string& text) {
    return matches(
        lower(text),
        R"(^([a-z]|p\([^)]*\)|[a-z]+\s+[0-9]+|[a-z]+\s+and\s+[a-z]+|user|assistant|we|team)$)");
}
bool mention(const std::string& value,const std::string& segment) {
    const auto expected = scalar(value);
    if (expected.dimension.empty()) {
        auto head=lower(segment);
        const std::string_view punctuation=" \t\r\n.,;:!?)]}\"'`(";
        while (!head.empty() && punctuation.find(head.front()) != std::string_view::npos) {
            head.erase(0, 1);
        }
        const auto key=lower(value);
        if (key.empty() || !head.starts_with(key)) {
            return false;
        }
        if (head.size() == key.size()) {
            return true;
        }
        const auto tail=std::string_view(head).substr(key.size());
        return punctuation.find(tail.front())!=std::string_view::npos
            ||tail.starts_with("。")||tail.starts_with("！")||tail.starts_with("？");
    }
    if (expected.dimension == "date_or_period") {
        auto key=lower(value);
        key=std::regex_replace(key,std::regex(R"(,?\s*20[0-9]{2})"),"");
        return lower(segment).find(key)!=std::string::npos;
    }
    // Later clauses (e.g. saving $15/month) cannot change the value dimension.
    const std::string_view punctuation=" \t\r\n.,;:)]\"'`(";
    const auto bound=std::min<std::size_t>(segment.size(),256);
    for(std::size_t end=1;end<=bound;++end) {
        const bool decimal=end<segment.size() && segment[end]=='.'
            && end>0 && segment[end-1]>='0' && segment[end-1]<='9'
            && end+1<segment.size() && segment[end+1]>='0' && segment[end+1]<='9';
        const bool boundary=end==segment.size() || punctuation.find(segment[end])!=std::string_view::npos;
        if (!boundary || decimal) {
            continue;
        }
        auto prefix=segment.substr(0,end);
        while (!prefix.empty() && punctuation.find(prefix.front()) != std::string_view::npos) {
            prefix.erase(0, 1);
        }
        while (!prefix.empty() && punctuation.find(prefix.back()) != std::string_view::npos) {
            prefix.pop_back();
        }
        const auto candidate=scalar(prefix);
        // A bare decimal is also syntactically a version until its unit arrives.
        if (candidate.dimension == "version" && expected.dimension != "version" &&
            !prefix.starts_with("v")) {
            continue;
        }
        if (!candidate.dimension.empty()) {
            return !expected.dimension.empty() && expected.dimension == candidate.dimension &&
                   expected.key == candidate.key;
        }
    }
    return false;
}
int direction(const SlotObservation& first, const SlotObservation& second) {
    // Sentence boundaries preserve decimal/version dots. A transition may not
    // borrow its "from" and "to" from different sentences.
    const auto text = lower(first.source_text);
    const std::regex pat(R"(\bfrom\s+(.+?)\s+to\s+(.+?)(?=\bfrom\b|$))");
    int result=0;
    auto inspect=[&](const std::string& sentence) {
        for(std::sregex_iterator i(sentence.begin(),sentence.end(),pat),end;i!=end;++i) {
            const auto left = (*i)[1].str();
            const auto right = (*i)[2].str();
            const bool forward = mention(first.value, left) && mention(second.value, right);
            const bool reverse = mention(second.value, left) && mention(first.value, right);
            if (forward == reverse) {
                continue;
            }
            const int match_direction = forward ? 1 : -1;
            if (result != 0 && result != match_direction) {
                return false;
            }
            result = match_direction;
        }
        return true;
    };
    std::size_t start=0;
    auto digit = [](char character) { return character >= '0' && character <= '9'; };
    for(std::size_t i=0;i<text.size();++i) {
        const bool decimal=text[i]=='.'&&i>0&&i+1<text.size()&&digit(text[i-1])&&digit(text[i+1]);
        const bool wide=text.compare(i,3,"。")==0||text.compare(i,3,"！")==0||text.compare(i,3,"？")==0;
        const bool boundary=wide||text[i]=='\n'||text[i]=='!'||text[i]=='?'||(text[i]=='.'&&!decimal);
        if (!boundary) {
            continue;
        }
        const std::size_t end=i+(wide?3U:1U);
        if (!inspect(text.substr(start, end - start))) {
            return 0;
        }
        start = end;
        if (wide) {
            i += 2;
        }
    }
    if (start < text.size() && !inspect(text.substr(start))) {
        return 0;
    }
    return result;
}
// Conservative shallow noun-phrase identity. The same extracted slot may
// describe distinct entities; retain the full subject phrase and modifiers.
// No corpus IDs, product names, or lexical aliases are used here.
std::string entity_scope(const SlotObservation& observation) {
    auto text = lower(observation.source_text);
    if (text.empty()) {
        return lower(observation.subject);
    }
    text=std::regex_replace(text,std::regex("_")," ");
    const std::regex finite(R"(\b(is|are|was|were|has|have|had|will|can|could|should|must|does|do|did|[a-z]+s?\s+after)\b)");
    std::smatch match;
    if (std::regex_search(text, match, finite)) {
        text = text.substr(0, static_cast<std::size_t>(match.position()));
    } else {
        const auto end=text.find_first_of("0123456789.,;:!?\n");
        if (end != std::string::npos) {
            text.resize(end);
        }
    }
    text=std::regex_replace(text,std::regex(R"(\b(the|a|an|now|currently|previously|already)\b)"),"");
    text=std::regex_replace(text,std::regex(R"(\s+)")," ");
    while (!text.empty() && text.front() == ' ') {
        text.erase(0, 1);
    }
    while (!text.empty() && text.back() == ' ') {
        text.pop_back();
    }
    return text.empty() ? lower(observation.subject) : text;
}
}
SlotType type_slot(const std::vector<SlotObservation>& obs) {
    if (obs.empty()) {
        return {false, "", "insufficient_values"};
    }
    const auto& first = obs.front();
    for (const auto& observation : obs) {
        if (observation.tenant_id != first.tenant_id || observation.holder_id != first.holder_id ||
            observation.subject != first.subject || observation.predicate != first.predicate ||
            lower(observation.polarity) != "pos") {
            return {false,"","scope_or_polarity_mismatch"};
        }
    }
    const auto predicate = lower(first.predicate);
    static const std::set<std::string> blacklist={
        "has_property","prefers","likes","wants","is_a","knows","use","uses","tell","ask","plan","plans_to",
        "promises","depends_on","related_to","responsible_for","part_of","member_of","doubts","implement",
        "review","requires","includes","contains","schedule"};
    if (blacklist.contains(predicate)) {
        return {false, "", "tier3_collection"};
    }
    static const std::set<std::string> whitelist={
        "lives_in","resides_in","located_in","located_at","current_location","location","home_address","address","timezone",
        "works_at","employed_by","employer","current_employer","works_as","job_title","role","current_role","occupation",
        "position","title","major","degree_program","marital_status","relationship_status","status","current_status",
        "project_status","stage","phase","current_phase","version","current_version","os","operating_system",
        "primary_language","priority","severity","age","salary","income","budget","total_budget","monthly_budget",
        "daily_budget","price","cost","weight","goal_weight","savings_goal","target_amount","gpa","grade","frequency",
        "deadline","due_date","target_date","start_date","end_date","scheduled_for","sleep_schedule","wake_time","bedtime"};
    if (predicate != "has_value" && !whitelist.contains(predicate)) {
        return {false, "", "unknown_predicate"};
    }
    std::set<std::string> dims;
    std::set<std::string> values;
    for (const auto& observation : obs) {
        const auto parsed = scalar(observation.value);
        dims.insert(parsed.dimension);
        values.insert(parsed.dimension + ":" + parsed.key);
    }
    if (obs.size() > 1 && values.size() < 2) {
        return {false, "", "duplicate"};
    }
    // Spatial route/granularity variants such as "bangkok" versus
    // "ho chi minh city to bangkok" are not evidence of relocation.
    for (std::size_t i = 0; i < obs.size(); ++i) {
        for (std::size_t j = i + 1; j < obs.size(); ++j) {
            const auto left = scalar(obs[i].value);
            const auto right = scalar(obs[j].value);
            if (left.dimension.empty() && right.dimension.empty() && left.key != right.key &&
                !left.key.empty() && !right.key.empty() &&
                (left.key.find(right.key) != std::string::npos ||
                 right.key.find(left.key) != std::string::npos)) {
                return {false, "", "text_granularity_duplicate"};
            }
        }
    }

    if (predicate == "has_value") {
        if (generic(first.subject)) {
            return {false, "", "generic_subject"};
        }
        if (dims.size() != 1 || dims.contains("")) {
            return {false, "", "heterogeneous_or_untyped"};
        }
        return {true,*dims.begin(),"tier2_scalar"};
    }
    if (predicate == "located_at" || predicate == "located_in" || predicate == "lives_in" ||
        predicate == "resides_in" || predicate == "location") {
        for (const auto& dimension : dims) {
            if (dimension == "date_or_period" || dimension == "clock_time" ||
                dimension.starts_with("currency:")) {
                return {false, "", "spatial_type_error"};
            }
        }
    }
    if (dims.size() > 1) {
        return {false, "", "tier1_heterogeneous"};
    }
    return {true,dims.contains("")?"canonical_text":*dims.begin(),"tier1_whitelist"};
}
std::vector<SupersedesEdge> build_state_chain(const std::vector<SlotObservation>& obs) {
    const auto type=type_slot(obs);
    if (!type.functional) {
        return {};
    }
    std::vector<const SlotObservation*> sorted;
    sorted.reserve(obs.size());
    for (const auto& observation : obs) {
        sorted.push_back(&observation);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto* left, const auto* right) {
        return std::tie(left->observed_at, left->engram_ref, left->id) <
               std::tie(right->observed_at, right->engram_ref, right->id);
    });
    std::vector<SupersedesEdge> out;
    std::set<std::string> old_mentions;
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        for (std::size_t j = i + 1; j < sorted.size(); ++j) {
            const auto& left = *sorted[i];
            const auto& right = *sorted[j];
            if (left.engram_ref.empty() || left.engram_ref != right.engram_ref) {
                continue;
            }
            const int order = direction(left, right);
            const auto& newer = order > 0 ? right : left;
            const auto& older = order > 0 ? left : right;
            if ((order != 0) && newer.id != older.id && !newer.observed_at.empty() &&
                !older.observed_at.empty()) {
                old_mentions.insert(older.id);
                out.push_back({newer.id, older.id, newer.observed_at, type.dimension});
            }
        }
    }
    // Repeated confirmations are one active state cohort. On a real change,
    // supersede every supporting observation, not just the last duplicate.
    std::vector<const SlotObservation*> active;
    for (const auto* observation : sorted) {
        if (old_mentions.contains(observation->id)) {
            continue;
        }
        std::vector<const SlotObservation*> survivors;
        for(const auto* prior:active) {
            const bool changed = scalar(prior->value).key != scalar(observation->value).key;
            const bool ordered = prior->engram_ref != observation->engram_ref &&
                                 !prior->observed_at.empty() &&
                                 prior->observed_at < observation->observed_at;
            if (prior->id != observation->id && changed && ordered &&
                entity_scope(*prior) == entity_scope(*observation)) {
                out.push_back(
                    {observation->id, prior->id, observation->observed_at, type.dimension});
            } else {
                survivors.push_back(prior);
            }
        }
        active=std::move(survivors);
        active.push_back(observation);
    }
    // A multi-step same-chunk reversal can form a cycle even when no
    // individual pair reverses twice. Reject that ambiguous state graph.
    std::map<std::string,std::vector<std::string>> adjacency;
    std::map<std::string,std::size_t> indegree;
    for(const auto& edge:out) {
        adjacency[edge.newer_id].push_back(edge.older_id);
        indegree.try_emplace(edge.newer_id,0);
        ++indegree[edge.older_id];
    }
    std::vector<std::string> ready;
    for (const auto& [id, degree] : indegree) {
        if (degree == 0) {
            ready.push_back(id);
        }
    }
    std::size_t removed=0;
    while(!ready.empty()) {
        auto node_id = std::move(ready.back());
        ready.pop_back();
        ++removed;
        for (const auto& next : adjacency[node_id]) {
            if (--indegree[next] == 0) {
                ready.push_back(next);
            }
        }
    }
    if (removed != indegree.size()) {
        return {};
    }
    return out;
}
#ifndef STARLING_M123_PURE_ONLY
void project_state_chain(persistence::Connection& conn,const std::vector<SlotObservation>& obs) {
    if (obs.empty()) {
        return;
    }
    std::vector<SlotObservation> validated=obs;
    for (auto& observation : validated) {
        sqlite3_stmt* raw=nullptr;
        const char* sql="SELECT e.payload_inline,(SELECT MAX(m.observed_at) FROM source_unit_meta m "
            "WHERE m.tenant_id=e.tenant_id AND m.engram_ref=e.id AND m.provenance='source_time') "
            "FROM statements s JOIN engrams e ON e.tenant_id=s.tenant_id AND e.id=?1 "
            "WHERE s.tenant_id=?2 AND s.id=?3 AND s.holder_id=?4 AND s.subject_id=?5 "
            "AND s.predicate=?6 AND s.object_value=?7 AND lower(s.polarity)='pos' "
            "AND e.erased_at IS NULL AND e.retention_mode='audit_retain' "
            "AND EXISTS(SELECT 1 FROM json_each(s.evidence_json) j "
            "WHERE COALESCE(json_extract(j.value,'$.engram_id'),json_extract(j.value,'$.engram_ref'))=e.id "
            "AND (json_extract(j.value,'$.engram_id') IS NULL OR json_extract(j.value,'$.engram_ref') IS NULL "
            "OR json_extract(j.value,'$.engram_id')=json_extract(j.value,'$.engram_ref')))";
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw persistence::detail::make_sqlite_error(conn.raw(),"state projection evidence prepare");
        }
        persistence::StmtHandle statement(raw);
        const std::vector<std::string> values = {
            observation.engram_ref, observation.tenant_id, observation.id,   observation.holder_id,
            observation.subject,    observation.predicate, observation.value};
        for (std::size_t i = 0; i < values.size(); ++i) {
            persistence::detail::bind_sv(raw,static_cast<int>(i+1),values[i]);
        }
        if (sqlite3_step(raw) != SQLITE_ROW) {
            throw std::invalid_argument("state projection identity/source mismatch");
        }
        auto text = [](sqlite3_stmt* statement_handle, int column_index) {
            const auto* bytes = sqlite3_column_text(statement_handle, column_index);
            if (bytes == nullptr) {
                return std::string();
            }
            const std::span text_bytes(bytes, static_cast<std::size_t>(sqlite3_column_bytes(
                                                  statement_handle, column_index)));
            return std::string(text_bytes.begin(), text_bytes.end());
        };
        observation.observed_at = text(raw, 1);
        if (observation.observed_at.empty()) {
            throw std::invalid_argument("state projection requires source time");
        }
        observation.source_text.clear();
        const auto payload=text(raw,0);
        std::istringstream source(payload);
        std::string line;
        while(std::getline(source,line)) {
            const auto pos=line.find(' ');
            if (!line.starts_with("@starling/source-turn") || pos == std::string::npos) {
                continue;
            }
            const auto unit=nlohmann::json::parse(line.substr(pos+1),nullptr,false);
            if (unit.is_object() && unit.contains("text") && unit["text"].is_string()) {
                observation.source_text += unit["text"].get<std::string>() + "\n";
            }
        }
        if (observation.source_text.empty()) {
            observation.source_text = payload;  // legacy plain-text source payload
        }
    }
    const auto edges=build_state_chain(validated);

    // SAVEPOINT also works when called by an existing write transaction.
    conn.exec("SAVEPOINT left_state_projection");
    try {
        for (const auto& edge : edges) {
            sqlite3_stmt* raw=nullptr;
            if (sqlite3_prepare_v2(
                    conn.raw(),
                    "INSERT INTO left_state_supersedes "
                    "(tenant_id,newer_id,older_id,effective_at,slot_dimension) VALUES(?,?,?,?,?) "
                    "ON CONFLICT DO NOTHING",
                    -1, &raw, nullptr) != SQLITE_OK) {
                throw persistence::detail::make_sqlite_error(conn.raw(),"state chain prepare");
            }
            persistence::StmtHandle statement(raw);
            persistence::detail::bind_sv(raw,1,obs.front().tenant_id);
            persistence::detail::bind_sv(raw, 2, edge.newer_id);
            persistence::detail::bind_sv(raw, 3, edge.older_id);
            persistence::detail::bind_sv(raw, 4, edge.effective_at);
            persistence::detail::bind_sv(raw, 5, edge.dimension);
            if (sqlite3_step(raw) != SQLITE_DONE) {
                throw persistence::detail::make_sqlite_error(conn.raw(), "state chain write");
            }
        }
        conn.exec("RELEASE left_state_projection");
    } catch(...) {conn.exec("ROLLBACK TO left_state_projection");conn.exec("RELEASE left_state_projection");throw;}
}

std::vector<SlotObservation> visible_slot_observations(persistence::SqliteAdapter& adapter,
    const StatementRow& row,std::string_view observer,std::string_view as_of) {
    cognizer::KnowledgeFrontier frontier(adapter);
    const auto allowed=frontier.visible_engrams_at(row.tenant_id,observer,as_of);
    auto* database = adapter.connection().raw();
    sqlite3_stmt* raw=nullptr;
    const char* sql="SELECT s.id,s.object_value,s.observed_at,s.evidence_json,s.polarity "
        "FROM statements s WHERE tenant_id=? AND holder_id=? AND subject_id=? AND predicate=? "
        "AND review_status NOT IN ('rejected','pending_review')";
    if (sqlite3_prepare_v2(database, sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw persistence::detail::make_sqlite_error(database, "visible state slot prepare");
    }
    persistence::StmtHandle statement(raw);
    using persistence::detail::bind_sv;
    bind_sv(raw,1,row.tenant_id);bind_sv(raw,2,row.holder_id);bind_sv(raw,3,row.subject_id);
    bind_sv(raw,4,row.predicate);
    auto column = [](sqlite3_stmt* statement_handle, int column_index) {
        const auto* bytes = sqlite3_column_text(statement_handle, column_index);
        if (bytes == nullptr) {
            return std::string();
        }
        const std::span text_bytes(
            bytes, static_cast<std::size_t>(sqlite3_column_bytes(statement_handle, column_index)));
        return std::string(text_bytes.begin(), text_bytes.end());
    };
    std::vector<SlotObservation> out;
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(raw)) == SQLITE_ROW) {
        SlotObservation observation;
        observation.id = column(raw, 0);
        observation.tenant_id = row.tenant_id;
        observation.holder_id = row.holder_id;
        observation.subject = row.subject_id;
        observation.predicate = row.predicate;
        observation.value = column(raw, 1);
        observation.polarity = column(raw, 4);
        const auto evidence=nlohmann::json::parse(column(raw,3),nullptr,false);
        if (!evidence.is_array() || evidence.empty()) {
            continue;
        }
        bool visible=true;
        for (const auto& entry : evidence) {
            if (!entry.is_object()) {
                visible = false;
                break;
            }
            const auto* const id_key = entry.contains("engram_id") ? "engram_id" : "engram_ref";
            if (!entry.contains(id_key) || !entry[id_key].is_string()) {
                visible = false;
                break;
            }
            const auto engram_id = entry[id_key].get<std::string>();
            if (entry.contains("engram_id") && entry.contains("engram_ref") &&
                entry["engram_id"] != entry["engram_ref"]) {
                visible = false;
                break;
            }

            if (!allowed.contains(engram_id)) {
                visible = false;
                break;
            }
            sqlite3_stmt* eraw=nullptr;
            if (sqlite3_prepare_v2(
                    database,
                    "SELECT e.payload_inline,(SELECT MAX(m.observed_at) FROM source_unit_meta m "
                    "WHERE m.tenant_id=e.tenant_id AND m.engram_ref=e.id AND "
                    "m.provenance='source_time') "
                    "FROM engrams e WHERE tenant_id=? AND id=? "
                    "AND erased_at IS NULL AND retention_mode='audit_retain'",
                    -1, &eraw, nullptr) != SQLITE_OK) {
                throw persistence::detail::make_sqlite_error(database, "state source prepare");
            }
            persistence::StmtHandle evidence_statement(eraw);
            bind_sv(eraw, 1, row.tenant_id);
            bind_sv(eraw, 2, engram_id);
            if(sqlite3_step(eraw)!=SQLITE_ROW) {visible=false;break;}
            const auto anchor=column(eraw,1);
            if(anchor.empty()||anchor>as_of) {visible=false;break;}
            observation.observed_at = std::max(observation.observed_at, anchor);
            const auto payload=column(eraw,0);
            if (observation.engram_ref.empty()) {
                observation.engram_ref = engram_id;
            } else if (observation.engram_ref != engram_id) {
                observation.engram_ref = "";  // multi-source cannot imply same-chunk direction
            }
            std::string source_text;
            std::istringstream input(payload);
            std::string line;
            while(std::getline(input,line)) {
                const auto pos=line.find(' ');
                if(line.starts_with("@starling/source-turn")&&pos!=std::string::npos) {
                    const auto unit=nlohmann::json::parse(line.substr(pos+1),nullptr,false);
                    if (unit.is_object() && unit.contains("text") && unit["text"].is_string()) {
                        source_text+=unit["text"].get<std::string>()+"\n";
                    }
                }
            }
            observation.source_text += source_text.empty() ? payload : source_text;
        }
        if (evidence.size() != 1) {
            observation.engram_ref.clear();
        }
        if (visible) {
            out.push_back(std::move(observation));
        }
    }
    if (step_result != SQLITE_DONE) {
        throw persistence::detail::make_sqlite_error(database, "visible state slot step");
    }
    return out;
}

#endif
std::string state_marker(std::string_view observed,std::string_view superseded,std::string_view as_of) {
    if (as_of.empty() || observed.empty() || observed > as_of) {
        return "";
    }
    if (!superseded.empty() && superseded <= as_of) {
        return "[SUPERSEDED valid_to="+std::string(superseded)+"]";
    }
    return "[CURRENT]";
}
}
