#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cmath>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/embedding/embedding_adapter.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/memory/memory_ops.hpp"
#include "starling/neocortex/common_ground_container.hpp"
#include "starling/neocortex/persona_container.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/retrieval/basic_retriever.hpp"
#include "starling/retrieval/budget_router.hpp"
#include "starling/retrieval/episode_gist.hpp"
#include "starling/retrieval/retrieval_planner.hpp"
#include "starling/retrieval/semantic_retriever.hpp"
#include "starling/retrieval/source_retriever.hpp"
#include "starling/security/reader_policy.hpp"
#include "starling/store/episodic_event_store.hpp"
#include "starling/store/perception_state_store.hpp"
#include "starling/tom/mentalizing.hpp"
#include "starling/vector/pattern_separator.hpp"
#include "starling/vector/source_vector_index.hpp"
#include "starling/vector/vector_index.hpp"
#include "starling/vector/vector_math.hpp"

namespace {

using namespace starling;
constexpr const char* kNow = "2026-11-29T12:00:00Z";

struct HardeningRig {
    std::unique_ptr<persistence::SqliteAdapter> a =
        persistence::SqliteAdapter::open(":memory:");
    embedding::StubEmbeddingAdapter emb{8};
    vector::SqliteBlobVectorIndex idx;
    retrieval::SemanticRetriever semantic{*a, emb, idx};
    retrieval::RetrievalPlanner planner{*a, semantic};

    sqlite3* db() { return a->connection().raw(); }

    void seed_engram(const std::string& id,
                     const std::vector<std::string>& readers,
                     const std::string& payload = "source evidence",
                     const std::string& created_at = "2026-01-01T00:00:00Z") {
        persistence::Stmt s(
            db(),
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,"
            "privacy_class,source_item_id,content_hash,payload_inline,retention_mode,created_at) "
            "VALUES(?1,'default','test','test','test','test',?1,?1,?2,'audit_retain',?3)");
        s.bind(id, payload, created_at);
        s.step_done();
        if (!readers.empty()) {
            cognizer::KnowledgeFrontier(*a).record_presence_from_statement(
                "default", readers, id, created_at, a->connection());
        }
    }

    void seed_statement(const std::string& id,
                        const std::string& holder,
                        const std::string& subject,
                        const std::string& predicate,
                        const std::string& value,
                        const std::string& evidence_json,
                        const std::string& observed_at = "2026-06-01T00:00:00Z",
                        const std::string& derived_json = "[]",
                        const std::string& state = "consolidated",
                        const std::string& review = "approved",
                        const std::string& modality = "knows") {
        persistence::Stmt s(
            db(),
            "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
            "subject_id,predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "derived_from_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) "
            "VALUES(?1,'default',?2,'first_person','cognizer',?3,?4,'str',?5,?1,'v1',"
            "?11,'pos',0.9,?6,0.5,'{}',0.0,?6,'user_input',?7,?8,?9,?10,0,?6,?6)");
        s.bind(id, holder, subject, predicate, value, observed_at,
               evidence_json, derived_json, state, review, modality);
        s.step_done();
    }

    retrieval::PlannerQuery base_query(const std::string& querier,
                                       const std::vector<std::string>& audience = {}) {
        retrieval::PlannerQuery q;
        q.tenant_id = "default";
        q.querier = querier;
        q.audience_parties = audience;
        q.subject_id = "topic";
        q.predicate = "knows";
        q.as_of_iso8601 = kNow;
        q.query_id = "hardening-q";
        q.k = 10;
        return q;
    }
};

// ── F-01a: CommonGroundContainer::read must fail closed (never skip ReaderPolicy) ──
TEST(HardeningF01, CommonGroundReadEnforcesReaderPolicyWhenAudienceOmitted) {
    HardeningRig rig;
    rig.seed_engram("eng-shared", {"alice", "bob"}, "shared decision");
    rig.seed_engram("eng-alice-only", {"alice"}, "alice private secret");
    rig.seed_statement("s-shared", "alice", "project", "knows", "SHARED_PLAN",
                       R"([{"engram_ref":"eng-shared"}])");
    rig.seed_statement("s-priv", "alice", "project", "knows", "ALICE_ONLY_SECRET",
                       R"([{"engram_ref":"eng-alice-only"}])");

    rig.a->connection().exec(R"SQL(
        INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,created_at,updated_at) VALUES
          ('cg-1','default','s-shared','grounded','["alice","bob"]','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),
          ('cg-2','default','s-priv','grounded','["alice","bob"]','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');
    )SQL");

    neocortex::CommonGroundContainer cg(*rig.a);
    cg.rebuild(rig.a->connection(), "default", "alice::bob", "2026-06-02T00:00:00Z");

    // Omitting audience on scoped ref MUST derive ReaderPolicy({alice, bob}) and hide s-priv!
    const auto view = cg.read(rig.a->connection(), "default", "alice::bob");
    EXPECT_TRUE(view.found);
    ASSERT_EQ(view.grounded.size(), 1U);
    EXPECT_NE(view.grounded[0].find("SHARED_PLAN"), std::string::npos);
    for (const auto& line : view.grounded) {
        EXPECT_EQ(line.find("ALICE_ONLY_SECRET"), std::string::npos);
    }

    // Legacy unscoped ref with omitted audience MUST fail closed (empty).
    cg.rebuild(rig.a->connection(), "default", "legacy-unscoped", "2026-06-02T00:00:00Z");
    const auto legacy_view = cg.read(rig.a->connection(), "default", "legacy-unscoped");
    EXPECT_TRUE(legacy_view.found);
    EXPECT_TRUE(legacy_view.grounded.empty());
}

// ── F-01b: BasicRetriever must block LIKE substring bypass & multi-evidence laundering ──
TEST(HardeningF01, BasicRetrieverBlocksSubstringAndLaunderingBypass) {
    HardeningRig rig;
    rig.seed_engram("eng-1", {"alice"}, "public");
    rig.seed_engram("eng-10", {"bob"}, "secret bob-only");

    rig.seed_statement("s-sub", "alice", "bob", "knows", "SUBSTRING_LEAK",
                       R"([{"engram_ref":"eng-10"}])");
    rig.seed_statement("s-mix", "alice", "bob", "knows", "LAUNDERED_LEAK",
                       R"([{"engram_ref":"eng-1"},{"engram_ref":"eng-10"}])");

    retrieval::BasicRetriever retriever(*rig.a);
    retrieval::BasicRetrieverParams p;
    p.tenant_id = "default";
    p.holder_id = "alice";
    p.intent = retrieval::QueryIntent::FACT_LOOKUP;
    p.subject_id = "bob";
    p.predicate = "knows";
    p.as_of_iso8601 = kNow;
    p.trace_id = "tr";
    p.query_id = "qid";
    p.apply_frontier_filter = true;

    const auto res = retriever.run(p);
    EXPECT_TRUE(res.rows.empty())
        << "Substring engram id ('eng-1' matching 'eng-10') or mixed evidence must never pass";
}

// ── F-02: Extract-mode cross-audience dedup must NEVER escalate ACL ──
TEST(HardeningF02, ExtractModeCrossAudienceDedupNeverEscalatesAcl) {
    HardeningRig rig;
    const std::string text = "I agree.";

    memoryops::RememberParams alice_p;
    alice_p.tenant_id = "default";
    alice_p.holder_id = "agent";
    alice_p.interlocutor = "alice";
    alice_p.adapter_name = "chat";
    alice_p.source_prefix = "turn:";
    alice_p.created_at_iso8601 = "2026-06-01T10:00:00Z";
    alice_p.payload.assign(text.begin(), text.end());
    const auto alice_prep = memoryops::remember_prepare(*rig.a, alice_p);
    ASSERT_FALSE(alice_prep.engram_ref.empty());
    EXPECT_EQ(alice_prep.outcome, "accepted");

    rig.seed_statement("s-alice-priv", "agent", "topic", "knows", "ALICE_PRIVATE_SECRET",
                       nlohmann::json::array({{{"engram_ref", alice_prep.engram_ref}}}).dump());

    // Bob utters the EXACT SAME string "I agree." in a separate conversation with agent!
    memoryops::RememberParams bob_p = alice_p;
    bob_p.interlocutor = "bob";
    bob_p.created_at_iso8601 = "2026-06-01T10:05:00Z";
    const auto bob_prep = memoryops::remember_prepare(*rig.a, bob_p);
    ASSERT_FALSE(bob_prep.engram_ref.empty());
    EXPECT_NE(bob_prep.engram_ref, alice_prep.engram_ref)
        << "Bob must NEVER join Alice's private engram_ref via identical payload dedup";
    EXPECT_EQ(bob_prep.outcome, "accepted");

    // Bob must NOT be able to read Alice's private statement!
    const auto bob_res = rig.planner.run(rig.base_query("agent", {"bob"}));
    EXPECT_EQ(bob_res.context_pack.find("ALICE_PRIVATE_SECRET"), std::string::npos);

    // Repeating Alice's identical (audience, text) must still be idempotent.
    const auto alice_repeat = memoryops::remember_prepare(*rig.a, alice_p);
    EXPECT_EQ(alice_repeat.outcome, "idempotent");
    EXPECT_EQ(alice_repeat.engram_ref, alice_prep.engram_ref);
}

// ── F-03a: No frontier_deny existence oracle or secret receipt leakage ──
TEST(HardeningF03, SecretInsertProducesByteIdenticalOutputAndReceiptForBob) {
    HardeningRig rig;
    auto q = rig.base_query("agent", {"bob"});
    const auto before = rig.planner.run(q);
    EXPECT_TRUE(before.abstained);
    EXPECT_EQ(before.receipt.abstention_reason, "low_score");

    // Alice inserts a secret statement (plus one with malformed semantic_claim_json)
    rig.seed_engram("eng-secret", {"agent", "alice"}, "secret info");
    rig.seed_statement("s-secret-1", "agent", "topic", "knows", "SECRET_ALPHA",
                       R"([{"engram_ref":"eng-secret"}])");
    rig.seed_statement("s-secret-bad-claim", "agent", "topic", "knows", "SECRET_BAD",
                       R"([{"engram_ref":"eng-secret"}])");
    rig.a->connection().exec(
        "UPDATE statements SET semantic_claim_json='{' WHERE id='s-secret-bad-claim'");

    const auto after = rig.planner.run(q);
    EXPECT_EQ(after.context_pack, before.context_pack)
        << "Adding Alice-only secret must not change Bob's context_pack (no frontier_deny oracle)";
    EXPECT_EQ(after.receipt.abstention_reason, before.receipt.abstention_reason);
    EXPECT_EQ(after.receipt.frontier_masked_count, 0);
    EXPECT_EQ(after.receipt.candidate_counts.fetched, before.receipt.candidate_counts.fetched);
    EXPECT_EQ(after.receipt.claim_exclusions, before.receipt.claim_exclusions);
    EXPECT_EQ(after.receipt.plan_steps.size(), before.receipt.plan_steps.size());
    for (std::size_t i = 0; i < std::min(after.receipt.plan_steps.size(), before.receipt.plan_steps.size()); ++i) {
        EXPECT_EQ(after.receipt.plan_steps[i].step, before.receipt.plan_steps[i].step);
        EXPECT_EQ(after.receipt.plan_steps[i].detail, before.receipt.plan_steps[i].detail);
    }
}

// ── F-03b: Secret-to-public conflicts_with covert channel must be zero ──
TEST(HardeningF03, SecretConflictEdgeProducesByteIdenticalOutputForBob) {
    HardeningRig rig;
    rig.seed_engram("eng-pub", {"agent", "alice", "bob"}, "public fact");
    rig.seed_statement("s-pub", "agent", "topic", "knows", "PUBLIC_VALUE",
                       R"([{"engram_ref":"eng-pub"}])");

    auto q = rig.base_query("agent", {"bob"});
    const auto before = rig.planner.run(q);
    ASSERT_FALSE(before.abstained);
    ASSERT_EQ(before.entries.size(), 1U);
    EXPECT_NE(before.context_pack.find("PUBLIC_VALUE"), std::string::npos);
    EXPECT_EQ(before.context_pack.find("[CONFLICT]"), std::string::npos);

    // Alice inserts a secret statement conflicting with s-pub!
    rig.seed_engram("eng-priv", {"agent", "alice"}, "secret contradiction");
    rig.seed_statement("s-priv", "agent", "topic", "knows", "SECRET_VALUE",
                       R"([{"engram_ref":"eng-priv"}])");
    rig.a->connection().exec(
        "INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) "
        "VALUES('edge-secret-conflict','default','s-priv','s-pub','conflicts_with',1.0,'2026-06-02T00:00:00Z')");

    const auto after = rig.planner.run(q);
    EXPECT_EQ(after.context_pack, before.context_pack)
        << "Secret-to-public conflicts_with edge must be completely invisible to Bob";
    EXPECT_EQ(after.abstained, before.abstained);
    EXPECT_EQ(after.receipt.abstention_reason, before.receipt.abstention_reason);
    ASSERT_EQ(after.entries.size(), before.entries.size());
    EXPECT_EQ(after.entries[0].label, before.entries[0].label);

    // Meanwhile Alice (who CAN see both endpoints) DOES see the conflict!
    const auto alice_res = rig.planner.run(rig.base_query("agent", {"alice"}));
    EXPECT_TRUE(alice_res.abstained);
    EXPECT_EQ(alice_res.receipt.abstention_reason, "conflict_unresolved");
}

// ── F-03c: Pre-masking starvation in statement_main ──
TEST(HardeningF03, SecretRowsNeverStarveAuthorizedPublicRows) {
    HardeningRig rig;
    rig.seed_engram("eng-pub", {"agent", "alice", "bob"}, "public");
    rig.seed_engram("eng-priv", {"agent", "alice"}, "secret");

    for (int i = 0; i < 5; ++i) {
        rig.seed_statement("pub-" + std::to_string(i), "agent", "topic", "knows",
                           "PUB_" + std::to_string(i), R"([{"engram_ref":"eng-pub"}])",
                           "2026-05-0" + std::to_string(i + 1) + "T00:00:00Z");
    }
    for (int i = 0; i < 50; ++i) {
        char ts[32];
        std::snprintf(ts, sizeof(ts), "2026-06-10T00:%02d:00Z", i);
        rig.seed_statement("priv-" + std::to_string(i), "agent", "topic", "knows",
                           "PRIV_" + std::to_string(i), R"([{"engram_ref":"eng-priv"}])", ts);
    }

    auto q = rig.base_query("agent", {"bob"});
    q.k = 5;
    const auto res = rig.planner.run(q);
    ASSERT_FALSE(res.abstained);
    EXPECT_EQ(res.entries.size(), 5U) << "50 newer secret Alice rows must not starve Bob's 5 public rows";
    for (const auto& e : res.entries) {
        EXPECT_TRUE(e.row.id.starts_with("pub-")) << "Leaked non-public row: " << e.row.id;
    }
}

// ── F-04: channel_kind="occluded" turns must be unreadable ──
TEST(HardeningF04, OccludedChannelTurnsAreUnreadableAcrossAllPaths) {
    HardeningRig rig;
    const std::string secret_text = "OCCLUDED_WHISPER_TOKEN";

    memoryops::RememberParams light_occ;
    light_occ.tenant_id = "default";
    light_occ.holder_id = "agent";
    light_occ.adapter_name = "test";
    light_occ.source_prefix = "occ:";
    light_occ.created_at_iso8601 = "2026-06-01T00:00:00Z";
    light_occ.valid_time_iso8601 = "2026-06-01T00:00:00Z";
    light_occ.session_id = "room-1";
    light_occ.turn_index = 1;
    light_occ.channel_kind = "occluded";
    light_occ.mode = memoryops::RememberMode::LightIndex;
    light_occ.audience_parties = {"agent", "alice", "bob"};
    light_occ.payload.assign(secret_text.begin(), secret_text.end());

    const auto prep = memoryops::remember_prepare(*rig.a, light_occ);
    ASSERT_FALSE(prep.engram_ref.empty());

    security::ReaderPolicy bob_pol(*rig.a, "default", {"bob"}, kNow);
    EXPECT_FALSE(bob_pol.engram(prep.engram_ref));
    security::ReaderPolicy agent_pol(*rig.a, "default", {"agent"}, kNow);
    EXPECT_FALSE(agent_pol.engram(prep.engram_ref));

    const auto frontier = cognizer::KnowledgeFrontier(*rig.a).visible_engrams_at("default", "bob", kNow);
    EXPECT_FALSE(frontier.contains(prep.engram_ref));

    auto q = rig.base_query("agent", {"bob"});
    EXPECT_TRUE(rig.planner.search_authorized_turns(q, "OCCLUDED_WHISPER_TOKEN", 20).empty());
    EXPECT_TRUE(rig.planner.expand_turn_window(q, prep.engram_ref, "c0", 2).empty());
    EXPECT_TRUE(rig.planner.trace_entity_timeline(q, "OCCLUDED_WHISPER_TOKEN", 20).empty());
}

// ── F-08: what_does_X_think_chain default channel_trust=0.0 & filtered relays ──
TEST(HardeningF08, MentalizingRelayDefaultsUntrustedAndRejectsUnauthorizedRelays) {
    HardeningRig rig;
    rig.seed_engram("relay-ev", {"alice", "bob"}, "alice told bob");
    rig.seed_statement("relay-ok", "alice", "ball", "tell", "B",
                       R"([{"engram_ref":"relay-ev"}])", "2026-01-02T00:00:00Z",
                       "[]", "consolidated", "approved", "occurred");
    store::EpisodicEventRow ev;
    ev.statement_id = "relay-ok";
    ev.tenant_id = "default";
    ev.seq = 2;
    ev.participants_json = R"(["Alice","BOB"])";
    ev.location = "B";
    ev.action_raw = "tell";
    store::EpisodicEventStore(rig.a->connection()).upsert(ev);

    store::PerceptionStateStore ps(rig.a->connection());
    for (const auto& who : {"alice", "bob", "carol"}) {
        ps.upsert({"default", who, "ball", "location", "A", "2026-01-01T00:00:00Z", 1, "obs-1"});
    }
    ps.upsert({"default", "bob", "ball", "location", "B", "2026-01-02T00:00:00Z", 2, "relay-ok"});

    cognizer::KnowledgeFrontier f(*rig.a);
    // Default (channel_trust omitted -> 0.0): untrusted hearsay must NOT override observation!
    const auto def = tom::mentalizing::what_does_X_think_chain(
        *rig.a, f, {"alice", "bob"}, "ball", "default", kNow);
    ASSERT_TRUE(def.has_belief);
    EXPECT_EQ(def.state_value, "A");

    // Explicit trust >= 0.5 with case-normalized participants + valid authorized relay -> "B"
    const auto trusted = tom::mentalizing::what_does_X_think_chain(
        *rig.a, f, {"alice", "bob"}, "ball", "default", kNow, 1.0);
    ASSERT_TRUE(trusted.has_belief);
    EXPECT_EQ(trusted.state_value, "B");

    // Unauthorized relay (no evidence) must NEVER be trusted even when channel_trust=1.0!
    rig.seed_statement("relay-unauth", "alice", "ball", "tell", "C",
                       "[]", "2026-01-03T00:00:00Z",
                       "[]", "consolidated", "approved", "occurred");
    store::EpisodicEventRow ev_unauth;
    ev_unauth.statement_id = "relay-unauth";
    ev_unauth.tenant_id = "default";
    ev_unauth.seq = 3;
    ev_unauth.participants_json = R"(["alice","bob"])";
    ev_unauth.location = "C";
    ev_unauth.action_raw = "tell";
    store::EpisodicEventStore(rig.a->connection()).upsert(ev_unauth);
    ps.upsert({"default", "bob", "ball", "location", "C", "2026-01-03T00:00:00Z", 3, "relay-unauth"});
    const auto unauth_check = tom::mentalizing::what_does_X_think_chain(
        *rig.a, f, {"alice", "bob"}, "ball", "default", kNow, 1.0);
    ASSERT_TRUE(unauth_check.has_belief);
    EXPECT_EQ(unauth_check.state_value, "B") << "Unauthorized relay C must be ignored in favor of authorized relay B";

    // Rejected relay must NEVER be trusted even when channel_trust=1.0!
    rig.a->connection().exec("UPDATE statements SET review_status='rejected' WHERE id='relay-ok'");
    const auto rejected = tom::mentalizing::what_does_X_think_chain(
        *rig.a, f, {"alice", "bob"}, "ball", "default", kNow, 1.0);
    ASSERT_TRUE(rejected.has_belief);
    EXPECT_EQ(rejected.state_value, "A");
}

// ── F-09: Full-dimensional portable CELF avoids 32-D hash collapse & handles empty blobs ──
TEST(HardeningF09, FullDimensionalCelfPreserves64OrthogonalVectorsAndEmptyBlobs) {
    std::vector<retrieval::SubmodularCandidate> cands;
    for (std::size_t i = 0; i < 64; ++i) {
        std::vector<float> v(64, 0.0f);
        v[i] = 1.0f;
        cands.push_back({"id-" + std::to_string(i), "s0", 10, 0.9, vector::to_blob(v)});
    }
    // Also add an unembedded candidate with empty blob: must not throw!
    cands.push_back({"unembedded", "s1", 10, 0.9, ""});

    vector::NormalizedVectorCache cache;
    const auto sel = retrieval::BudgetRouter::celf(cands, 650, cache);
    EXPECT_EQ(sel.selected.size(), 65U)
        << "64 orthogonal 64-D vectors + 1 unembedded must all be selected (no 32-D hash collision)";
}

// ── F-10: PersonaContainer rebuild non-interference & duplicate diverge outbox safety ──
TEST(HardeningF10, PrivateRebuildPreservesPublicSlotAndDuplicateDivergeNeverCrashes) {
    HardeningRig rig;
    rig.seed_engram("e-pub", {"agent", "alice", "bob"}, "coffee");
    rig.seed_engram("e-priv", {"agent", "alice"}, "tea");
    rig.seed_statement("s-pub", "agent", "agent", "preference", "coffee",
                       R"([{"engram_ref":"e-pub"}])", "2026-02-01T00:00:00Z");
    rig.seed_statement("s-priv", "agent", "agent", "preference", "tea",
                       R"([{"engram_ref":"e-priv"}])", "2026-03-01T00:00:00Z");

    neocortex::PersonaContainer pc(*rig.a);
    pc.rebuild(rig.a->connection(), "default", "agent",
               {{"s-pub", "self_model_anchor", "preference", "coffee", 0.9}},
               "2026-02-01T00:00:00Z");

    const auto bob_before = pc.read(rig.a->connection(), "default", "agent",
                                    {"agent", "bob"}, "2026-03-15T00:00:00Z");
    ASSERT_TRUE(bob_before.found);
    ASSERT_EQ(bob_before.dimensions.at("preference"), "coffee");

    // Alice's private rebuild must NEVER wipe out Bob's public slot!
    pc.rebuild(rig.a->connection(), "default", "agent",
               {{"s-priv", "self_model_anchor", "preference", "tea", 0.9}},
               "2026-03-01T00:00:00Z");

    const auto bob_after = pc.read(rig.a->connection(), "default", "agent",
                                   {"agent", "bob"}, "2026-03-15T00:00:00Z");
    EXPECT_EQ(bob_after.dimensions, bob_before.dimensions);
    EXPECT_EQ(bob_after.source_statement_ids, bob_before.source_statement_ids);

    // Two simultaneous diverged reader-groups / dimensions + repeat rebuild must NEVER crash on outbox UNIQUE!
    rig.seed_statement("s-pub-prof", "bob", "agent", "preference", "water",
                       R"([{"engram_ref":"e-pub"}])", "2026-03-02T00:00:00Z");
    rig.seed_statement("s-priv-prof", "alice", "agent", "preference", "juice",
                       R"([{"engram_ref":"e-priv"}])", "2026-03-02T00:00:00Z");
    const std::vector<neocortex::AnchorStatement> diverged = {
        {"s-pub", "self_model_anchor", "preference", "coffee", 0.95},
        {"s-pub-prof", "profile_anchor", "preference", "water", 0.1},
        {"s-priv", "self_model_anchor", "preference", "tea", 0.95},
        {"s-priv-prof", "profile_anchor", "preference", "juice", 0.1},
    };
    EXPECT_NO_THROW(pc.rebuild(rig.a->connection(), "default", "agent", diverged, "2026-03-02T00:00:00Z"));
    EXPECT_NO_THROW(pc.rebuild(rig.a->connection(), "default", "agent", diverged, "2026-03-03T00:00:00Z"));
}

// ── Bonus: PatternSeparator Modified Gram-Schmidt eliminates antipodal flip ──
TEST(HardeningPatternSeparator, FiveCollinearHighCosineNeighborsNeverFlipAntipodal) {
    const std::vector<float> e{0.99f, 0.14f, 0.0f};
    const std::vector<std::pair<std::string, std::vector<float>>> neighbors = {
        {"n1", {1.0f, 0.0f, 0.0f}},
        {"n2", {0.9999f, 0.01f, 0.0f}},
        {"n3", {0.9999f, -0.01f, 0.0f}},
        {"n4", {1.0f, 0.0f, 0.0f}},
        {"n5", {0.9998f, 0.02f, 0.0f}},
    };
    const auto res = vector::separate(e, neighbors, 0.85, 1.0);
    const double sim_to_raw = vector::cosine(res.index_vector, e);
    EXPECT_GT(sim_to_raw, 0.5)
        << "Modified Gram-Schmidt must preserve positive alignment with raw embedding; got " << sim_to_raw;
    // Also verify separation still moves away from the collinear direction when an orthogonal component exists
    const std::vector<float> e3d{0.98f, 0.0f, 0.199f};
    const std::vector<std::pair<std::string, std::vector<float>>> col5 = {
        {"c1", {1.0f, 0.0f, 0.0f}},
        {"c2", {1.0f, 0.0f, 0.0f}},
        {"c3", {1.0f, 0.0f, 0.0f}},
        {"c4", {1.0f, 0.0f, 0.0f}},
        {"c5", {1.0f, 0.0f, 0.0f}},
    };
    const auto res3d = vector::separate(e3d, col5, 0.85, 1.0);
    EXPECT_GT(vector::cosine(res3d.index_vector, e3d), 0.5);
    EXPECT_LT(vector::cosine(res3d.index_vector, {1.0f, 0.0f, 0.0f}),
              vector::cosine(e3d, {1.0f, 0.0f, 0.0f}));
}


// ── F-01c: SemanticRetriever enforces audience intersection & prevents starvation ──
TEST(HardeningF01, SemanticRetrieverEnforcesAudienceIntersectionWithoutStarvation) {
    HardeningRig rig;
    rig.seed_engram("eng-pub", {"agent", "alice", "bob"}, "public fact");
    rig.seed_engram("eng-priv", {"agent", "alice"}, "secret fact");

    const auto qvec = rig.emb.embed("shared query vector").vector;
    for (int i = 0; i < 20; ++i) {
        const std::string id = "sem-priv-" + std::to_string(i);
        rig.seed_statement(id, "agent", "topic", "knows", "SECRET_" + std::to_string(i),
                           R"([{"engram_ref":"eng-priv"}])");
        rig.idx.insert(rig.a->connection(), id, "default", qvec);
    }
    for (int i = 0; i < 3; ++i) {
        const std::string id = "sem-pub-" + std::to_string(i);
        rig.seed_statement(id, "agent", "topic", "knows", "PUBLIC_" + std::to_string(i),
                           R"([{"engram_ref":"eng-pub"}])");
        rig.idx.insert(rig.a->connection(), id, "default", qvec);
    }

    retrieval::SemanticRetrieverParams sp;
    sp.tenant_id = "default";
    sp.holder_id = "agent";
    sp.query_text = "shared query vector";
    sp.k = 3;
    sp.audience_parties = {"bob"};
    sp.as_of_iso8601 = kNow;
    sp.enforce_reader_policy = true;

    const auto res = rig.semantic.vector_recall(rig.a->connection(), sp);
    EXPECT_FALSE(res.degraded);
    ASSERT_EQ(res.rows.size(), 3U);
    for (const auto& hit : res.rows) {
        EXPECT_TRUE(hit.row.id.starts_with("sem-pub-")) << "Leaked secret row: " << hit.row.id;
    }
}

// ── F-01d: ObserverRetriever enforces strict audience intersection & revocation ──
TEST(HardeningF01, ObserverRetrieverEnforcesAudienceIntersectionAndRevocation) {
    HardeningRig rig;
    const nlohmann::json turns = nlohmann::json::array({
        {{"speaker", "Alice"}, {"text", "shared copper lantern plan"}, {"session_id", "s1"},
         {"turn_index", 0}, {"audience", {"Alice", "Bob"}}, {"provenance", "source_time"}, {"turn_id", nullptr}, {"observed_at", "2026-06-01T00:00:00Z"}},
        {{"speaker", "Alice"}, {"text", "private copper lantern secret"}, {"session_id", "s1"},
         {"turn_index", 1}, {"audience", {"Alice"}}, {"provenance", "source_time"}, {"turn_id", nullptr}, {"observed_at", "2026-06-01T00:01:00Z"}},
    });
    const auto saved = nlohmann::json::parse(retrieval::retain_source_turns(
        *rig.a, "default", {"Alice", "Bob"}, turns.dump(), "2026-06-01T00:00:00Z"));
    ASSERT_GE(saved["engram_refs"].size(), 2U);

    retrieval::ObserverRetriever observer(*rig.a, rig.semantic);
    retrieval::ObserverQuery q;
    q.tenant_id = "default";
    q.allowed_holders = {"Alice", "Bob"};
    q.audience_parties = {"Alice", "Bob"};
    q.question = "copper lantern";
    q.as_of_iso8601 = kNow;
    q.mode = "sources";

    const auto res = nlohmann::json::parse(observer.run(q));
    EXPECT_EQ(res["source_count"].get<int>(), 1);
    const auto block = res["block"].get<std::string>();
    EXPECT_NE(block.find("shared copper lantern plan"), std::string::npos);
    EXPECT_EQ(block.find("private copper lantern secret"), std::string::npos);

    // Revoking Bob's access to the shared engram must immediately hide it.
    for (const auto& ref : saved["engram_refs"]) {
        cognizer::KnowledgeFrontier(*rig.a).record_explicit_negation(
            "default", "Bob", "", ref.get<std::string>(), "2026-06-02T00:00:00Z", rig.a->connection());
    }
    const auto after_revoke = nlohmann::json::parse(observer.run(q));
    EXPECT_EQ(after_revoke["source_count"].get<int>(), 0);
}

// ── F-03d: Pre-masking starvation in source_lane (mixed-audience engram) ──
TEST(HardeningF03, SourceLaneSecretClausesNeverStarvePublicClauses) {
    HardeningRig rig;
    nlohmann::json payload_turns = nlohmann::json::array();
    for (int i = 0; i < 30; ++i) {
        payload_turns.push_back({{"speaker", "agent"}, {"text", "secret topic item " + std::to_string(i)},
                                 {"session_id", "mixed"}, {"turn_index", i},
                                 {"audience", {"agent", "alice"}}, {"provenance", "source_time"}, {"turn_id", nullptr}, {"observed_at", "2026-06-01T00:00:00Z"}});
    }
    for (int i = 0; i < 5; ++i) {
        payload_turns.push_back({{"speaker", "agent"}, {"text", "public topic item " + std::to_string(i)},
                                 {"session_id", "mixed"}, {"turn_index", 30 + i},
                                 {"audience", {"agent", "alice", "bob"}}, {"provenance", "source_time"}, {"turn_id", nullptr}, {"observed_at", "2026-06-01T00:00:00Z"}});
    }
    const std::string encoded = extractor::claim_source_turn_payload(payload_turns.dump(), false);
    rig.seed_engram("eng-mixed-starve", {"agent", "alice", "bob"}, encoded, "2026-06-01T00:00:00Z");

    vector::SqliteSourceVectorIndex src_idx;
    const auto qvec = rig.emb.embed("topic").vector;
    const auto units = nlohmann::json::parse(extractor::claim_source_units(encoded));
    ASSERT_EQ(units.size(), 35U);
    for (std::size_t i = 0; i < units.size(); ++i) {
        const std::string cid = units[i].at("clause_id").get<std::string>();
        const std::string aud = (i < 30) ? R"(["agent","alice"])" : R"(["agent","alice","bob"])";
        persistence::Stmt m(
            rig.db(),
            "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
            "audience_json,turn_index,observed_at,provenance) VALUES('default','eng-mixed-starve',?,'agent','mixed',?,?,'2026-06-01T00:00:00Z','source_time')");
        m.bind(cid, aud, static_cast<std::int64_t>(i));
        m.step_done();
        src_idx.upsert(rig.a->connection(), {"default", "eng-mixed-starve", cid},
                       {"agent", "mixed", "2026-06-01T00:00:00Z", "source_time"},
                       qvec, "stub", 8);
    }

    auto q = rig.base_query("agent", {"bob"});
    q.subject_id.clear();
    q.predicate.clear();
    q.text = "topic";
    q.k = 5;
    retrieval::SourceLaneDeps lane;
    lane.index = &src_idx;
    lane.embedder = &rig.emb;
    lane.dim = 8;
    lane.model = "stub";
    lane.tau_source = 0.25;
    lane.k_source = 5;
    lane.k_max = 10;
    lane.chunk_byte_budget = 16000;
    q.source_lane = lane;

    const auto res = rig.planner.run(q);
    ASSERT_FALSE(res.abstained);
    EXPECT_EQ(res.source_entries.size(), 5U) << "30 secret clauses must never starve Bob's 5 public clauses";
    for (const auto& se : res.source_entries) {
        EXPECT_NE(se.text.find("public topic item"), std::string::npos);
        EXPECT_EQ(se.text.find("secret topic item"), std::string::npos);
    }
}

// ── F-04b: Extract-mode occluded channel is also unreadable ──
TEST(HardeningF04, ExtractModeOccludedChannelIsUnreadable) {
    HardeningRig rig;
    const std::string text = "Extract occluded turn";
    memoryops::RememberParams p;
    p.tenant_id = "default";
    p.holder_id = "agent";
    p.interlocutor = "bob";
    p.adapter_name = "chat";
    p.source_prefix = "ext-occ:";
    p.created_at_iso8601 = "2026-06-01T00:00:00Z";
    p.channel_kind = "occluded";
    p.payload.assign(text.begin(), text.end());

    const auto prep = memoryops::remember_prepare(*rig.a, p);
    ASSERT_FALSE(prep.engram_ref.empty());
    rig.seed_statement("s-ext-occ", "agent", "topic", "knows", "OCCLUDED_EXTRACT_SECRET",
                       nlohmann::json::array({{{"engram_ref", prep.engram_ref}}}).dump());

    const auto res = rig.planner.run(rig.base_query("agent", {"bob"}));
    EXPECT_EQ(res.context_pack.find("OCCLUDED_EXTRACT_SECRET"), std::string::npos);
}

// ── F-09b: Gist CELF relevance uses real query score (not hardcoded 1.0) & unembedded gist safe ──
TEST(HardeningF09, UnembeddedGistInJointCelfUsesComputedRelevanceAndDoesNotThrow) {
    HardeningRig rig;
    const nlohmann::json turns = nlohmann::json::array({
        {{"speaker", "agent"}, {"text", "alpha target report"}, {"session_id", "s1"},
         {"turn_index", 0}, {"audience", {"agent", "bob"}}, {"provenance", "source_time"}, {"turn_id", nullptr}, {"observed_at", "2026-06-01T00:00:00Z"}},
    });
    const std::string encoded = extractor::claim_source_turn_payload(turns.dump(), false);
    rig.seed_engram("eng-src", {"agent", "bob"}, encoded, "2026-06-01T00:00:00Z");
    rig.seed_engram("eng-gist-unembedded", {"agent", "bob"}, "alpha task planned for next quarter", "2026-06-01T00:00:00Z");

    vector::SqliteSourceVectorIndex src_idx;
    const auto units = nlohmann::json::parse(extractor::claim_source_units(encoded));
    const std::string cid = units[0].at("clause_id").get<std::string>();
    persistence::Stmt m(
        rig.db(),
        "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
        "audience_json,turn_index,observed_at,provenance) VALUES('default','eng-src',?,'agent','s1','[\"agent\",\"bob\"]',0,'2026-06-01T00:00:00Z','source_time')");
    m.bind(cid);
    m.step_done();
    src_idx.upsert(rig.a->connection(), {"default", "eng-src", cid},
                   {"agent", "s1", "2026-06-01T00:00:00Z", "source_time"},
                   rig.emb.embed("alpha").vector, "stub", 8);

    retrieval::EpisodeGistStore gstore(*rig.a);
    gstore.put({"gist-unemb", "default", "ep1", "[PLANNED] alpha " + std::string(120, 'w'),
                "2026-06-02T00:00:00Z", {"eng-gist-unembedded"}, {"agent", "bob"}});

    auto q = rig.base_query("agent", {"bob"});
    q.subject_id.clear();
    q.predicate.clear();
    q.text = "alpha";
    q.include_episode_gists = true;
    retrieval::SourceLaneDeps lane;
    lane.index = &src_idx;
    lane.embedder = &rig.emb;
    lane.dim = 8;
    lane.model = "stub";
    lane.tau_source = 0.25;
    lane.k_source = 10;
    lane.k_max = 10;
    lane.chunk_byte_budget = 26000;
    lane.budget_router_enabled = true;
    lane.budget_router_alpha = 0.0;
    lane.budget_router_b_min = 26000;
    lane.budget_router_b_max = 32000;
    lane.budget_router_hard_cap = 32000;
    q.source_lane = lane;

    EXPECT_NO_THROW({
        const auto res = rig.planner.run(q);
        EXPECT_FALSE(res.abstained);
        EXPECT_NE(res.context_pack.find("alpha target report"), std::string::npos);
        EXPECT_NE(res.context_pack.find("[EPISODE_GIST]"), std::string::npos);
    });
}


TEST(HardeningF06, StatusContradictionValidationRejectsNegatedAndMetadataBypassedGists) {
    // Contradictory tags must throw
    EXPECT_THROW(
        starling::retrieval::validate_episode_gist_status(
            "[COMPLETED] [PLANNED] User completed the migration.",
            "User completed the migration."),
        std::invalid_argument);
    // Direct negated English & Chinese sources must throw when gist claims [COMPLETED]
    EXPECT_THROW(
        starling::retrieval::validate_episode_gist_status(
            "[COMPLETED] User completed the migration.",
            "We have not completed the migration yet."),
        std::invalid_argument);
    EXPECT_THROW(
        starling::retrieval::validate_episode_gist_status(
            "[COMPLETED] Alice completed the audit.",
            "Alice plans to finish the audit next month."),
        std::invalid_argument);
    EXPECT_THROW(
        starling::retrieval::validate_episode_gist_status(
            "[COMPLETED] 任务已完成。",
            "任务尚未完成，计划下周处理。"),
        std::invalid_argument);
    // Genuine completed source succeeds
    EXPECT_NO_THROW(
        starling::retrieval::validate_episode_gist_status(
            "[COMPLETED] Alice completed the migration.",
            "Alice completed the migration and verified checksums."));
}

TEST(HardeningF07, UnboundedAsOfStillEnforcesSecurityRevocationAndAcl) {
    HardeningRig rig;

    rig.seed_engram("e-pub", {"alice", "bob"}, "public evidence", "2026-06-01T10:00:00Z");
    rig.seed_engram("e-rev", {"alice", "bob"}, "revoked evidence", "2026-06-01T10:00:00Z");
    rig.seed_engram("e-sec", {"alice"}, "alice secret", "2026-06-01T10:00:00Z");

    // Holder="bob" statements observed AFTER as_of (2026-06-05)
    rig.seed_statement("s-future-pub", "bob", "project", "status", "ALPHA_READY",
                       R"([{"engram_ref":"e-pub"}])", "2026-06-05T10:00:00Z");
    // Revoked statement observed AFTER as_of
    rig.seed_statement("s-future-rev", "bob", "project", "status", "REVOKED_SECRET",
                       R"([{"engram_ref":"e-rev"}])", "2026-06-05T10:00:00Z");
    // Alice-only secret observed AFTER as_of
    rig.seed_statement("s-future-sec", "bob", "project", "status", "ALICE_PRIVATE",
                       R"([{"engram_ref":"e-sec"}])", "2026-06-05T10:00:00Z");

    // Revoke e-rev for Bob
    cognizer::KnowledgeFrontier kf(*rig.a);
    kf.record_explicit_negation("default", "bob", "s-future-rev", "e-rev", "2026-06-01T12:00:00Z", rig.a->connection());

    retrieval::PlannerQuery q;
    q.tenant_id = "default";
    q.querier = "bob";
    q.subject_id = "project";
    q.predicate = "status";
    q.as_of_iso8601 = "2026-06-02T00:00:00Z";
    q.audience_parties = {"bob"};
    q.query_id = "f07-q";
    q.k = 10;
    q.bound_statements_by_as_of = false;

    auto out = rig.planner.run(q);
    EXPECT_NE(out.context_pack.find("ALPHA_READY"), std::string::npos);
    EXPECT_EQ(out.context_pack.find("REVOKED_SECRET"), std::string::npos);
    EXPECT_EQ(out.context_pack.find("ALICE_PRIVATE"), std::string::npos);

    // When bound_statements_by_as_of = true, s-future-pub is also excluded by observed_at > as_of
    q.bound_statements_by_as_of = true;
    auto bounded = rig.planner.run(q);
    EXPECT_EQ(bounded.context_pack.find("ALPHA_READY"), std::string::npos);
}

}  // namespace
