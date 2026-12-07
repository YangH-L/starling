#include "starling/extractor/extractor.hpp"
#include "starling/extractor/fake_llm_adapter.hpp"
#include "starling/memory/memory_digest.hpp"
#include "starling/memory/memory_events.hpp"
#include "starling/memory/memory_ops.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/retrieval/source_retriever.hpp"
#include "starling/tom/belief_tracker.hpp"
#include "starling/tom/mentalizing.hpp"
#include "starling/tom/second_order.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <cstdint>

#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace starling::tom {
namespace {

constexpr const char* kTenant = "default";
constexpr const char* kEpoch = "2026-01-01T00:00:00Z";
constexpr const char* kBeliefJson =
    R"JSON([{"holder":"self","holder_perspective":"FIRST_PERSON","subject":"launch","predicate":"status","object":"on track","modality":"BELIEVES","polarity":"POS","nesting_depth":0}])JSON";

std::unique_ptr<persistence::SqliteAdapter> make_adapter() {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    return adapter;
}

void insert_self_cognizer(persistence::Connection& conn, const std::string& id) {
    persistence::Stmt st(
        conn.raw(),
        "INSERT INTO cognizers(id,tenant_id,kind,canonical_name,"
        "canonical_name_normalized,external_id,created_at,last_seen_at) "
        "VALUES(?1,'default','self',?1,?1,'','2026-01-01T00:00:00Z','2026-01-01T00:00:00Z')");
    st.bind(id);
    st.step_done();
}

int count_rows(persistence::Connection& conn, const std::string& sql) {
    persistence::Stmt st(conn.raw(), sql.c_str());
    EXPECT_TRUE(st.step_row());
    return sqlite3_column_int(st.raw(), 0);
}

std::string text_col(persistence::Connection& conn, const std::string& sql) {
    persistence::Stmt st(conn.raw(), sql.c_str());
    if (!st.step_row()) {
        return {};
    }
    const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(st.raw(), 0));
    return txt != nullptr ? std::string(txt) : std::string{};
}

class AlwaysFailingLLMAdapter final : public extractor::LLMAdapter {
public:
    extractor::LLMResponse extract(std::string_view, std::string_view) override {
        return {.raw_xml = "", .ok = false, .error = "forced failure"};
    }
};

class EpisodicChannelLLMAdapter final : public extractor::LLMAdapter {
public:
    extractor::LLMResponse extract(std::string_view prompt, std::string_view) override {
        if (prompt.find("[episodic extractor") != std::string_view::npos) {
            return {.raw_xml = R"JSON([{"actor":"alice","actor_kind":"cognizer","action":"placed","theme":"keys"}])JSON",
                    .ok = true};
        }
        return {.raw_xml = "[]", .ok = true};
    }
};

std::vector<std::string> query_strings(persistence::Connection& conn, const std::string& sql) {
    std::vector<std::string> out;
    persistence::Stmt st(conn.raw(), sql.c_str());
    while (st.step_row()) {
        const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(st.raw(), 0));
        if (txt != nullptr) {
            out.emplace_back(txt);
        }
    }
    return out;
}

}  // namespace

TEST(SecondOrderMulti, ThreePartyPublicFirstStatementAndAbsentSelf) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    // Absent cognizer with kind='self' MUST NEVER receive statements Alice didn't share with dave.
    insert_self_cognizer(conn, "dave");

    extractor::FakeLLMAdapter llm;
    llm.set_default_response(extractor::LLMResponse{.raw_xml = kBeliefJson, .ok = true});

    memoryops::RememberParams pub_params;
    pub_params.tenant_id = kTenant;
    pub_params.holder_id = "alice";
    pub_params.interlocutor = "bob";
    pub_params.adapter_name = "facade";
    pub_params.source_prefix = "mem-";
    pub_params.audience = {"carol", "alice", "bob"};

    const auto pub = memoryops::remember_event(
        *adapter, llm, pub_params, memoryops::RememberPrompts{},
        "turn-pub-1", "alice: the launch is on track", kEpoch);
    ASSERT_EQ(pub.outcome, "accepted");
    ASSERT_FALSE(pub.extraction_failed);
    ASSERT_EQ(pub.statement_ids.size(), 1U);
    const std::string& s_alice_id = pub.statement_ids[0];

    // Both bob and carol receive second-order nested statements (bob believes S_alice,
    // carol believes S_alice) with non-empty engram_ref in evidence_json and distinct span_keys.
    std::set<std::string> span_keys;
    for (const std::string& observer : {"bob", "carol"}) {
        const auto nested = mentalizing::what_does_X_think_Y_believes(
            *adapter, observer, "alice", kTenant, "2026-01-01T01:00:00Z",
            /*max_unwrap=*/4, /*include_volatile=*/true);
        ASSERT_EQ(nested.size(), 1U) << "observer=" << observer;
        EXPECT_EQ(nested[0].outer.holder_id, observer);
        EXPECT_EQ(nested[0].outer.subject_id, "alice");
        EXPECT_EQ(nested[0].outer.predicate, "believes");
        EXPECT_EQ(nested[0].outer.object_kind, "statement");
        EXPECT_EQ(nested[0].outer.object_value, s_alice_id);
        EXPECT_EQ(nested[0].inner.id, s_alice_id);

        const auto evid = nlohmann::json::parse(nested[0].outer.evidence_json);
        ASSERT_TRUE(evid.is_array());
        ASSERT_FALSE(evid.empty());
        EXPECT_EQ(evid[0].value("engram_ref", ""), pub.engram_ref);
        EXPECT_FALSE(pub.engram_ref.empty());

        const std::string payload = text_col(
            conn,
            "SELECT payload_json FROM bus_events WHERE event_type='statement.written' "
            "AND primary_id='" + nested[0].outer.id + "'");
        ASSERT_FALSE(payload.empty());
        const auto pj = nlohmann::json::parse(payload);
        const std::string sk = pj.value("extraction_span_key", "");
        EXPECT_NE(sk.find("tom2:" + observer + ":alice:"), std::string::npos) << sk;
        span_keys.insert(sk);

        // Presence log was already recorded for observer on pub.engram_ref.
        EXPECT_EQ(count_rows(
            conn,
            "SELECT COUNT(*) FROM cognizer_presence_log WHERE tenant_id='default' "
            "AND cognizer_id='" + observer + "' AND engram_id='" + pub.engram_ref + "'"),
            1);
    }
    EXPECT_EQ(span_keys.size(), 2U);

    // Absent dave (kind='self') receives ZERO nested statements.
    EXPECT_EQ(count_rows(
        conn, "SELECT COUNT(*) FROM statements WHERE holder_id='dave'"), 0);
    EXPECT_EQ(count_rows(
        conn, "SELECT COUNT(*) FROM cognizer_presence_log WHERE cognizer_id='dave'"), 0);

    // Private whisper: audience=["alice","bob"] -> nested ONLY for bob, ZERO new for carol/dave.
    memoryops::RememberParams priv_params = pub_params;
    priv_params.audience = {"alice", "bob"};
    const auto priv = memoryops::remember_event(
        *adapter, llm, priv_params, memoryops::RememberPrompts{},
        "turn-priv-2", "alice: secret launch code", kEpoch);
    ASSERT_EQ(priv.outcome, "accepted");
    ASSERT_EQ(priv.statement_ids.size(), 1U);

    const auto bob_after = mentalizing::what_does_X_think_Y_believes(
        *adapter, "bob", "alice", kTenant, "2026-01-01T01:00:00Z", 4, true);
    const auto carol_after = mentalizing::what_does_X_think_Y_believes(
        *adapter, "carol", "alice", kTenant, "2026-01-01T01:00:00Z", 4, true);
    EXPECT_EQ(bob_after.size(), 2U);
    EXPECT_EQ(carol_after.size(), 1U);
    EXPECT_EQ(count_rows(
        conn, "SELECT COUNT(*) FROM statements WHERE holder_id='dave'"), 0);

    // Legacy per_holder fallback (empty audience) must never synthesize bob or leak to dave.
    memoryops::RememberParams ph_params = pub_params;
    ph_params.audience.clear();
    const auto ph = memoryops::remember_event(
        *adapter, llm, ph_params, memoryops::RememberPrompts{},
        "turn-ph-3", "alice: legacy per-holder check", kEpoch);
    ASSERT_EQ(ph.outcome, "accepted");
    EXPECT_EQ(mentalizing::what_does_X_think_Y_believes(
                  *adapter, "bob", "alice", kTenant, "2026-01-01T01:00:00Z", 4, true).size(),
              2U);
    EXPECT_EQ(count_rows(
        conn, "SELECT COUNT(*) FROM statements WHERE holder_id='dave'"), 0);
}

TEST(SecondOrderMulti, LegacyBareStatementFixtureStillProducesSecondOrder) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    insert_self_cognizer(conn, "cog-self");

    {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES("
            "'bare-1','default','alice','FIRST_PERSON','entity','proj','status',"
            "'str','on track','h-bare-1','v1','believes','pos',0.8,"
            "'2026-06-12T09:00:00Z',0.5,'{}',0.0,'2026-06-12T09:00:00Z',"
            "'user_input','[]','[]','consolidated','approved',0,"
            "'2026-06-12T09:00:00Z','2026-06-12T09:00:00Z')");
        ins.step_done();
    }
    {
        persistence::Stmt ev(
            conn.raw(),
            "INSERT INTO bus_events(event_id,tenant_id,event_type,primary_id,"
            "aggregate_id,outbox_sequence,idempotency_key,payload_json,created_at) "
            "VALUES('ev-bare-1','default','statement.written','bare-1','bare-1',900001,"
            "'ik-bare-1','{\"stmt_id\":\"bare-1\",\"engram_ref_id\":\"\"}',"
            "'2026-06-12T09:00:00Z')");
        ev.step_done();
    }

    const auto stats = belief_tracker::tick_one_batch(*adapter);
    EXPECT_EQ(stats.events_processed, 1);
    EXPECT_EQ(stats.second_order_written, 1);
    EXPECT_EQ(count_rows(
        conn,
        "SELECT COUNT(*) FROM statements WHERE holder_id='cog-self' "
        "AND subject_id='alice' AND object_kind='statement' AND object_value='bare-1' "
        "AND provenance='tom_inferred'"),
        1);
}

TEST(SecondOrderMulti, EngramBoundStatementWithEmptyPerceivedByNeverFallsBackToSelf) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    insert_self_cognizer(conn, "cog-self");

    {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES("
            "'eng-stmt','default','alice','FIRST_PERSON','entity','proj','status',"
            "'str','secret','h-eng-stmt','v1','believes','pos',0.8,"
            "'2026-06-12T09:00:00Z',0.5,'{}',0.0,'2026-06-12T09:00:00Z',"
            "'user_input','[{\"engram_ref\":\"eng-secret\"}]','[]',"
            "'consolidated','approved',0,'2026-06-12T09:00:00Z','2026-06-12T09:00:00Z')");
        ins.step_done();
    }
    {
        persistence::Stmt ev(
            conn.raw(),
            "INSERT INTO bus_events(event_id,tenant_id,event_type,primary_id,"
            "aggregate_id,outbox_sequence,idempotency_key,payload_json,created_at) "
            "VALUES('ev-eng-1','default','statement.written','eng-stmt','eng-stmt',900001,"
            "'ik-eng-1','{\"stmt_id\":\"eng-stmt\",\"engram_ref_id\":\"eng-secret\"}',"
            "'2026-06-12T09:00:00Z')");
        ev.step_done();
    }

    const auto stats = belief_tracker::tick_one_batch(*adapter);
    EXPECT_EQ(stats.events_processed, 1);
    EXPECT_EQ(stats.second_order_written, 0);
    EXPECT_EQ(count_rows(
        conn, "SELECT COUNT(*) FROM statements WHERE holder_id='cog-self'"), 0);

    // Sub-case: legacy "engram_id" key WITH a real seeded engrams row and perceived_by_json='[]'
    // must hit the engram_exists guard and never fall back to kind='self'.
    {
        persistence::Stmt eng(
            conn.raw(),
            "INSERT INTO engrams(id,tenant_id,content_hash,source_kind,ingest_policy,"
            "ingest_mode,privacy_class,retention_mode,created_at) "
            "VALUES('eng-db','default','hash-eng-db','user_input','store','whole_record',"
            "'internal','audit_retain','2026-06-12T09:00:00Z')");
        eng.step_done();
    }
    {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES("
            "'eng-id-stmt','default','alice','FIRST_PERSON','entity','proj','status',"
            "'str','secret2','h-eng-id-stmt','v1','believes','pos',0.8,"
            "'2026-06-12T09:00:00Z',0.5,'{}',0.0,'2026-06-12T09:00:00Z',"
            "'user_input','[{\"engram_id\":\"eng-db\"}]','[]',"
            "'consolidated','approved',0,'2026-06-12T09:00:00Z','2026-06-12T09:00:00Z')");
        ins.step_done();
    }
    {
        persistence::Stmt ev(
            conn.raw(),
            "INSERT INTO bus_events(event_id,tenant_id,event_type,primary_id,"
            "aggregate_id,outbox_sequence,idempotency_key,payload_json,created_at) "
            "VALUES('ev-eng-2','default','statement.written','eng-id-stmt','eng-id-stmt',900002,"
            "'ik-eng-2','{\"stmt_id\":\"eng-id-stmt\",\"engram_ref_id\":\"eng-db\"}',"
            "'2026-06-12T09:00:00Z')");
        ev.step_done();
    }

    const auto stats_db = belief_tracker::tick_one_batch(*adapter);
    EXPECT_EQ(stats_db.events_processed, 1);
    EXPECT_EQ(stats_db.second_order_written, 0);
    EXPECT_EQ(count_rows(
        conn, "SELECT COUNT(*) FROM statements WHERE holder_id='cog-self'"), 0);
    {
        const auto direct = second_order::maybe_persist_second_order(
            conn, kTenant, "eng-id-stmt");
        EXPECT_FALSE(direct.persisted);
        EXPECT_EQ(direct.reason, "skip_empty_perceived_by");
    }
}

TEST(SecondOrderMulti, SourceAudienceTriggersSymmetricSecondOrderWithoutSelfLeak) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    // Absent cognizer with kind='self' MUST NEVER receive statements from shared source turns.
    insert_self_cognizer(conn, "dave");

    const std::string turns_json = nlohmann::json::array({{
        {"speaker", "alice"},
        {"text", "the launch is on track"},
        {"session_id", "scene-1"},
        {"turn_index", 0},
        {"audience", {"alice", "bob", "carol"}},
        {"turn_id", nullptr},
        {"observed_at", kEpoch},
        {"provenance", "source_time"},
    }}).dump();
    const auto retained = nlohmann::json::parse(retrieval::retain_source_turns(
        *adapter, kTenant, {"alice", "bob", "carol"}, turns_json, kEpoch));
    const std::string engram = retained["engram_refs"].at(0).get<std::string>();

    extractor::FakeLLMAdapter llm;
    llm.set_default_response(extractor::LLMResponse{.raw_xml = kBeliefJson, .ok = true});
    extractor::Extractor extr(conn, llm);
    const std::string payload_str = "alice: the launch is on track";
    const std::vector<std::uint8_t> payload_bytes(payload_str.begin(), payload_str.end());
    // Both explicit audience and interlocutor are empty: perceived_by comes strictly from source_unit_meta.
    const auto run_res = extr.run(engram, payload_bytes, "alice", kTenant, {}, "", {});
    ASSERT_EQ(run_res.status, extractor::ExtractionRunResult::Status::SUCCESS);
    ASSERT_EQ(run_res.accepted_statement_ids.size(), 1U);
    const std::string& src_stmt_id = run_res.accepted_statement_ids[0];
    EXPECT_EQ(text_col(conn, "SELECT perceived_by_json FROM statements WHERE id='" + src_stmt_id + "'"),
              R"(["alice","bob","carol"])");

    const auto stats = belief_tracker::tick_one_batch(*adapter);
    EXPECT_GE(stats.events_processed, 1);
    EXPECT_EQ(stats.second_order_written, 2);

    for (const std::string& observer : {"bob", "carol"}) {
        const auto nested = mentalizing::what_does_X_think_Y_believes(
            *adapter, observer, "alice", kTenant, "2026-01-01T01:00:00Z",
            /*max_unwrap=*/4, /*include_volatile=*/true);
        ASSERT_EQ(nested.size(), 1U) << "observer=" << observer;
        EXPECT_EQ(nested[0].outer.holder_id, observer);
        EXPECT_EQ(nested[0].outer.subject_id, "alice");
        EXPECT_EQ(nested[0].outer.object_value, src_stmt_id);
        EXPECT_EQ(nested[0].inner.id, src_stmt_id);
    }
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM statements WHERE holder_id='dave'"), 0);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM cognizer_presence_log WHERE cognizer_id='dave'"), 0);
}

TEST(RememberEventAudience, EpisodicExtractorPropagatesAudienceAndSkipsSecondOrder) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    insert_self_cognizer(conn, "dave");

    EpisodicChannelLLMAdapter llm;
    memoryops::RememberParams params;
    params.tenant_id = kTenant;
    params.holder_id = "alice";
    params.interlocutor = "bob";
    params.adapter_name = "facade";
    params.source_prefix = "mem-";
    params.audience = {"carol", "alice", "bob"};

    const auto res = memoryops::remember_event(
        *adapter, llm, params, memoryops::RememberPrompts{},
        "turn-ep-1", "alice placed the keys on the desk", kEpoch);
    ASSERT_EQ(res.outcome, "accepted");
    ASSERT_FALSE(res.extraction_failed);
    ASSERT_EQ(res.statement_ids.size(), 1U);
    const std::string& ep_stmt_id = res.statement_ids[0];

    EXPECT_EQ(text_col(conn, "SELECT modality FROM statements WHERE id='" + ep_stmt_id + "'"),
              "occurred");
    EXPECT_EQ(text_col(conn, "SELECT perceived_by_json FROM statements WHERE id='" + ep_stmt_id + "'"),
              R"(["alice","bob","carol"])");

    auto presence = query_strings(
        conn,
        "SELECT cognizer_id FROM cognizer_presence_log WHERE tenant_id='default' "
        "AND engram_id='" + res.engram_ref + "'");
    std::sort(presence.begin(), presence.end());
    EXPECT_EQ(presence, (std::vector<std::string>{"alice", "bob", "carol"}));

    auto told = query_strings(
        conn,
        "SELECT cognizer_id FROM cognizer_frontier_facts WHERE tenant_id='default' "
        "AND fact_kind='explicit_told' AND statement_id='" + ep_stmt_id + "'");
    std::sort(told.begin(), told.end());
    EXPECT_EQ(told, (std::vector<std::string>{"alice", "bob", "carol"}));

    // OCCURRED rows must NEVER trigger second-order meta-belief emission.
    EXPECT_EQ(count_rows(
        conn, "SELECT COUNT(*) FROM statements WHERE provenance='tom_inferred'"), 0);
    const auto direct = second_order::maybe_persist_second_order(
        conn, kTenant, ep_stmt_id, /*audience_authoritative=*/true);
    EXPECT_FALSE(direct.persisted);
    EXPECT_EQ(direct.reason, "skip_event");
}

TEST(RememberEventAudience, ConflictOnPendingRetryAndHolderCheck) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    extractor::FakeLLMAdapter llm;
    llm.set_default_response(extractor::LLMResponse{.raw_xml = kBeliefJson, .ok = true});

    // 1. Rejects holder not in audience (zero DB writes).
    memoryops::RememberParams bad_holder;
    bad_holder.tenant_id = kTenant;
    bad_holder.holder_id = "alice";
    bad_holder.interlocutor = "bob";
    bad_holder.adapter_name = "facade";
    bad_holder.source_prefix = "mem-";
    bad_holder.audience = {"bob", "carol"};
    EXPECT_THROW(
        (void)memoryops::remember_event(*adapter, llm, bad_holder, memoryops::RememberPrompts{},
                                        "k-bad-holder", "hi", kEpoch),
        std::invalid_argument);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM events"), 0);

    // Rejects empty member in audience (zero DB writes).
    memoryops::RememberParams bad_member = bad_holder;
    bad_member.audience = {"alice", "   "};
    EXPECT_THROW(
        (void)memoryops::remember_event(*adapter, llm, bad_member, memoryops::RememberPrompts{},
                                        "k-bad-member", "hi", kEpoch),
        std::invalid_argument);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM events"), 0);

    // 2. First attempt fails extraction with audience={" carol ", "alice", "bob", "alice"} -> pending.
    AlwaysFailingLLMAdapter failing;
    memoryops::RememberParams pub = bad_holder;
    pub.audience = {" carol ", "alice", "bob", "alice"};
    const auto failed = memoryops::remember_event(
        *adapter, failing, pub, memoryops::RememberPrompts{}, "k-retry", "alice: hi", kEpoch);
    EXPECT_TRUE(failed.extraction_failed);
    EXPECT_EQ(text_col(conn, "SELECT audience_json FROM events WHERE key='k-retry'"),
              R"(["alice","bob","carol"])");

    // 3. Pending retry with different audience throws EventConflict.
    memoryops::RememberParams diff_aud = pub;
    diff_aud.audience = {"alice", "bob"};
    EXPECT_THROW(
        (void)memoryops::remember_event(*adapter, llm, diff_aud, memoryops::RememberPrompts{},
                                        "k-retry", "alice: hi", kEpoch),
        memoryops::EventConflict);
    EXPECT_EQ(text_col(conn, "SELECT audience_json FROM events WHERE key='k-retry'"),
              R"(["alice","bob","carol"])");

    // 4. Pending retry with canonically identical audience succeeds and propagates perceived_by
    //    without altering scope_parties.
    memoryops::RememberParams same_aud = pub;
    same_aud.audience = {"bob", "carol", "alice"};
    const auto begun = memoryops::remember_event_begin(
        *adapter, same_aud, "k-retry", "alice: hi", kEpoch);
    EXPECT_EQ(begun.params.audience, (std::vector<std::string>{"alice", "bob", "carol"}));
    const auto extracted = memoryops::remember_event_extract(
        *adapter, llm, begun, memoryops::RememberPrompts{});
    const auto ok = memoryops::remember_event_finish(*adapter, llm, begun, extracted);
    ASSERT_FALSE(ok.extraction_failed);
    ASSERT_EQ(ok.statement_ids.size(), 1U);
    EXPECT_EQ(text_col(conn, "SELECT perceived_by_json FROM statements WHERE id='" +
                                 ok.statement_ids[0] + "'"),
              R"(["alice","bob","carol"])");
    EXPECT_EQ(text_col(conn, "SELECT scope_parties_json FROM statements WHERE id='" +
                                 ok.statement_ids[0] + "'"),
              R"(["alice","bob"])");

    // 5. Empty audience leaves events.audience_json='' so per_holder digest is untouched.
    auto adapter_empty_a = make_adapter();
    auto adapter_empty_b = make_adapter();
    memoryops::RememberParams legacy_p = bad_holder;
    legacy_p.audience.clear();
    (void)memoryops::remember_event(
        *adapter_empty_a, llm, legacy_p, memoryops::RememberPrompts{},
        "k-legacy", "alice: hi", kEpoch);
    (void)memoryops::remember_event(
        *adapter_empty_b, llm, legacy_p, memoryops::RememberPrompts{},
        "k-legacy", "alice: hi", kEpoch);
    EXPECT_EQ(text_col(adapter_empty_a->connection(),
                       "SELECT audience_json FROM events WHERE key='k-legacy'"),
              "");
    EXPECT_EQ(memoryops::digest(adapter_empty_a->connection(), kTenant),
              memoryops::digest(adapter_empty_b->connection(), kTenant));
    EXPECT_EQ(count_rows(adapter_empty_a->connection(),
                         "SELECT COUNT(*) FROM statements"),
              1);
}

TEST(SecondOrderMulti, NonBooleanAudienceAuthoritativeDoesNotThrow) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();

    auto seed_bare = [&](const std::string& stmt_id,
                         const std::string& ev_id,
                         int seq,
                         const std::string& payload_json) {
        {
            persistence::Stmt ins(
                conn.raw(),
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
                "predicate,object_kind,object_value,canonical_object_hash,"
                "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
                "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
                "perceived_by_json,consolidation_state,review_status,nesting_depth,"
                "created_at,updated_at) VALUES("
                "?1,'default','alice','FIRST_PERSON','entity','proj','status',"
                "'str',?2,?3,'v1','believes','pos',0.8,"
                "'2026-06-12T09:00:00Z',0.5,'{}',0.0,'2026-06-12T09:00:00Z',"
                "'user_input','[]','[\"alice\",\"bob\"]','consolidated','approved',0,"
                "'2026-06-12T09:00:00Z','2026-06-12T09:00:00Z')");
            ins.bind(stmt_id, "val-" + stmt_id, "h-" + stmt_id);
            ins.step_done();
        }
        {
            persistence::Stmt ev(
                conn.raw(),
                "INSERT INTO bus_events(event_id,tenant_id,event_type,primary_id,"
                "aggregate_id,outbox_sequence,idempotency_key,payload_json,created_at) "
                "VALUES(?1,'default','statement.written',?2,?2,?3,?4,?5,'2026-06-12T09:00:00Z')");
            ev.bind(ev_id, stmt_id, seq, "ik-" + ev_id, payload_json);
            ev.step_done();
        }
    };

    seed_bare("nb-null", "ev-nb-null", 900101,
              R"({"stmt_id":"nb-null","engram_ref_id":"","audience_authoritative":null})");
    seed_bare("nb-str", "ev-nb-str", 900102,
              R"({"stmt_id":"nb-str","engram_ref_id":"","audience_authoritative":"true"})");
    seed_bare("nb-absent", "ev-nb-absent", 900103,
              R"({"stmt_id":"nb-absent","engram_ref_id":""})");
    seed_bare("nb-true", "ev-nb-true", 900104,
              R"({"stmt_id":"nb-true","engram_ref_id":"","audience_authoritative":true})");

    belief_tracker::TickStats stats{};
    ASSERT_NO_THROW(stats = belief_tracker::tick_one_batch(*adapter));
    EXPECT_EQ(stats.events_processed, 4);
    // Absent or non-boolean audience_authoritative conservatively defaults to false (P1 #6);
    // only explicit boolean true generates symmetric second-order beliefs.
    EXPECT_EQ(stats.second_order_written, 1);
    EXPECT_EQ(count_rows(
        conn,
        "SELECT COUNT(*) FROM statements WHERE holder_id='bob' "
        "AND subject_id='alice' AND provenance='tom_inferred'"),
        1);
    EXPECT_EQ(count_rows(
        conn,
        "SELECT COUNT(*) FROM statements WHERE holder_id='bob' "
        "AND object_value='nb-true' AND provenance='tom_inferred'"),
        1);
}

TEST(SecondOrderMulti, IdenticalHybridWorldsProduceSameDigestAndOuterContentId) {
    auto a1 = make_adapter();
    auto a2 = make_adapter();
    extractor::FakeLLMAdapter llm;
    llm.set_default_response(extractor::LLMResponse{.raw_xml = kBeliefJson, .ok = true});

    memoryops::RememberParams params;
    params.tenant_id = kTenant;
    params.holder_id = "alice";
    params.interlocutor = "bob";
    params.adapter_name = "facade";
    params.source_prefix = "mem-";
    params.audience = {"alice", "bob"};

    std::string inner_1, inner_2;
    {
        const auto r1 = memoryops::remember_event(
            *a1, llm, params, memoryops::RememberPrompts{}, "ev-1", "alice: launch ready", kEpoch);
        const auto r2 = memoryops::remember_event(
            *a2, llm, params, memoryops::RememberPrompts{}, "ev-1", "alice: launch ready", kEpoch);
        ASSERT_EQ(r1.statement_ids.size(), 1u);
        ASSERT_EQ(r2.statement_ids.size(), 1u);
        inner_1 = r1.statement_ids[0];
        inner_2 = r2.statement_ids[0];
    }
    EXPECT_NE(inner_1, inner_2);

    const std::string outer_1 = text_col(
        a1->connection(),
        "SELECT id FROM statements WHERE holder_id='bob' AND object_kind='statement' LIMIT 1");
    const std::string outer_2 = text_col(
        a2->connection(),
        "SELECT id FROM statements WHERE holder_id='bob' AND object_kind='statement' LIMIT 1");
    ASSERT_FALSE(outer_1.empty());
    ASSERT_FALSE(outer_2.empty());
    EXPECT_NE(outer_1, outer_2);

    EXPECT_EQ(memoryops::digest(a1->connection(), kTenant),
              memoryops::digest(a2->connection(), kTenant));
    // Querying ONLY outer_id (without passing inner_id) must still resolve identical outer content_id.
    EXPECT_EQ(memoryops::content_ids(a1->connection(), kTenant, {outer_1}).at(outer_1),
              memoryops::content_ids(a2->connection(), kTenant, {outer_2}).at(outer_2));
}

}  // namespace starling::tom
