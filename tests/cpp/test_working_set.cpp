// test_working_set.cpp — P2.e Working Set(2026-06-11 自 Python 迁入 C++)。
// 端到端(五源汇集经 Memory 门面)由 tests/python/test_working_set.py 覆盖;
// 这里钉核心语义:优先级预算分配、截断记账、渲染标题、UTF-8 码点安全。

#include "starling/hippocampus/working_set.hpp"

#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/embedding/embedding_adapter.hpp"
#include "starling/neocortex/common_ground_container.hpp"
#include "starling/neocortex/persona_container.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/prospective/commitment_engine.hpp"
#include "starling/schema/common_ground_scope.hpp"
#include "starling/tom/common_ground_writer.hpp"
#include "starling/vector/vector_index.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <map>
#include <memory>
#include <string>

namespace starling::hippocampus {

TEST(WorkingSet, AssemblePriorityOrderAndBudget) {
    std::map<std::string, std::string> sections = {
        {"relevant_memories", std::string(200, 'm')},   // 50 tok
        {"persona", std::string(40, 'p')},              // 10 tok
        {"pending_commitments", std::string(40, 'c')},  // 10 tok
        {"affect", "salience 0.50"},
    };
    const auto cb = assemble(sections, 1000);
    ASSERT_EQ(cb.blocks.size(), 4u);
    // 行动关键优先:承诺 > 人设 > 记忆 > 情感(common_ground 缺省跳过)。
    EXPECT_EQ(cb.blocks[0].label, "pending_commitments");
    EXPECT_EQ(cb.blocks[1].label, "persona");
    EXPECT_EQ(cb.blocks[2].label, "relevant_memories");
    EXPECT_EQ(cb.blocks[3].label, "affect");
    EXPECT_TRUE(cb.truncated.empty());
    EXPECT_EQ(cb.blocks[0].token_estimate, 10);
}

TEST(WorkingSet, OverflowTruncatesByRemainingBudget) {
    // persona 10 tok 吃掉预算后,memories 只剩 0 → 截到 0 字符并记账;
    // 预算 12:persona(10)后剩 2 → memories 截到 8 字符。
    std::map<std::string, std::string> sections = {
        {"persona", std::string(40, 'p')},
        {"relevant_memories", std::string(200, 'm')},
    };
    const auto cb = assemble(sections, 12);
    ASSERT_EQ(cb.blocks.size(), 2u);
    EXPECT_EQ(cb.blocks[1].label, "relevant_memories");
    EXPECT_EQ(cb.blocks[1].content.size(), 8u);
    ASSERT_EQ(cb.truncated.size(), 1u);
    EXPECT_EQ(cb.truncated[0], "relevant_memories");
}

TEST(WorkingSet, RenderTitlesAndSkipsBlankBlocks) {
    std::map<std::string, std::string> sections = {
        {"pending_commitments", "- ⚠ DUE: bob owes design doc (by 2026-06-01T12:00:00Z)"},
        {"persona", "role: engineer"},
    };
    const auto out = assemble(sections, 100).render();
    EXPECT_NE(out.find("## Pending commitments"), std::string::npos);
    EXPECT_NE(out.find("## About me"), std::string::npos);
    EXPECT_NE(out.find("⚠ DUE"), std::string::npos);
    EXPECT_EQ(out.find("## Relevant memories"), std::string::npos);
}

TEST(WorkingSet, Utf8TruncationIsCodepointSafe) {
    // 估算与截断都按 Unicode 码点(对齐原 Python len()/切片语义):
    // 40 个中文字 = 10 tok;预算 3 → 截 12 个码点 = 36 字节,绝不切断序列。
    std::string cjk;
    for (int i = 0; i < 40; ++i) cjk += "记";
    EXPECT_EQ(estimate_tokens(cjk), 10);
    std::map<std::string, std::string> sections = {{"persona", cjk}};
    const auto cb = assemble(sections, 3);
    ASSERT_EQ(cb.blocks.size(), 1u);
    EXPECT_EQ(cb.blocks[0].content.size(), 36u);  // 12 码点 × 3 字节
    // 截断结果是合法 UTF-8:最后一字节不是孤立的续字节序列开头。
    EXPECT_EQ(cb.blocks[0].content, std::string(cjk.substr(0, 36)));
    ASSERT_EQ(cb.truncated.size(), 1u);
}

TEST(WorkingSet, StrictHolderScopeIsolatesInterlocutorProfileAtTickZero) {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    auto& conn = adapter->connection();

    // Cross-holder PersonaContainer data that strict_holder_scope=true must ignore.
    neocortex::PersonaContainer persona(*adapter);
    persona.rebuild(
        conn, "default", "alice",
        {
            {.stmt_id = "pc-1", .anchor_type = "self_model_anchor",
             .dimension = "role", .value = "secret_self_marker", .confidence = 0.9},
            {.stmt_id = "pc-2", .anchor_type = "profile_anchor",
             .dimension = "origin", .value = "bob_leak_marker", .confidence = 0.9},
        },
        "2026-06-01T00:00:00Z");

    auto insert_stmt = [&](const std::string& id, const std::string& holder,
                           const std::string& subject, const std::string& predicate,
                           const std::string& obj, const std::string& consolidation,
                           const std::string& review, const std::string& valid_to_sql,
                           double salience, const std::string& observed_at,
                           const std::string& object_kind = "str",
                           const std::string& provenance = "user_input") {
        const std::string sql =
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "valid_to,salience,affect_json,activation,last_accessed,provenance,"
            "evidence_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES(?1,'default',?2,'first_person',"
            "'cognizer',?3,?4,?11,?5,?6,'v1','BELIEVES','POS',0.9,?7," +
            valid_to_sql + ",?8,'{\"joy\":0.8}',0.0,?7,?12,'[]',?9,?10,0,?7,?7)";
        persistence::Stmt st(conn.raw(), sql.c_str());
        st.bind(id, holder, subject, predicate, obj, "h-" + id, observed_at,
                salience, consolidation, review, object_kind, provenance);
        st.step_done();
    };

    // bob's private statement about carol: must NEVER leak to alice.
    insert_stmt("s-bob", "bob", "carol", "secret", "bob_private_carol",
                "consolidated", "approved", "NULL", 0.9, "2026-06-01T01:00:00Z");
    // alice's volatile statement about carol at tick=0 (unbounded valid_to='').
    insert_stmt("s-alice-1", "alice", "carol", "role", "ally_engineer",
                "volatile", "approved", "''", 0.8, "2026-06-01T02:00:00Z");
    // alice's review_requested statement about carol (NULL valid_to): excluded under strict approval (P2 #6).
    insert_stmt("s-alice-2", "alice", "carol", "hobby", "chess_player",
                "volatile", "review_requested", "NULL", 0.6, "2026-06-01T03:00:00Z");
    // alice's rejected / pending / bounded valid_to / different subject statements: excluded.
    insert_stmt("s-alice-rej", "alice", "carol", "note", "rejected_marker",
                "consolidated", "rejected", "NULL", 0.9, "2026-06-01T04:00:00Z");
    insert_stmt("s-alice-pend", "alice", "carol", "note", "pending_marker",
                "consolidated", "pending_review", "NULL", 0.9, "2026-06-01T05:00:00Z");
    insert_stmt("s-alice-exp", "alice", "carol", "note", "expired_marker",
                "consolidated", "approved", "'2026-06-02T00:00:00Z'", 0.9,
                "2026-06-01T06:00:00Z");
    insert_stmt("s-alice-dave", "alice", "dave", "role", "dave_marker",
                "consolidated", "approved", "NULL", 0.9, "2026-06-01T07:00:00Z");
    // Second-order tom_inferred / object_kind='statement' row about carol: must NEVER
    // appear as raw UUID ("believes: <uuid>") inside ## About carol.
    insert_stmt("s-alice-tom2", "alice", "carol", "believes", "raw-stmt-uuid-999",
                "volatile", "approved", "NULL", 0.99, "2026-06-01T08:00:00Z",
                "statement", "tom_inferred");

    embedding::StubEmbeddingAdapter embedder(8);
    vector::SqliteBlobVectorIndex index;
    const auto emb = embedder.embed("ally_engineer").vector;
    index.insert(conn, "s-alice-tom2", "default", emb);
    index.insert(conn, "s-alice-1", "default", emb);

    retrieval::SemanticRetriever retriever(*adapter, embedder, index);

    WorkingSetParams strict_p;
    strict_p.tenant_id = "default";
    strict_p.agent_id = "alice";
    strict_p.interlocutor = "carol";
    strict_p.goal = "ally_engineer";
    strict_p.recall_k = 1;
    strict_p.include_volatile = true;
    strict_p.strict_holder_scope = true;

    const auto strict_cb = build_working_set(*adapter, retriever, strict_p);
    const std::string rendered = strict_cb.render();
    EXPECT_NE(rendered.find("## About carol"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("## About me"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("role: ally_engineer"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("chess_player"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("## Relevant memories"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("- carol role ally_engineer"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("## Current tone"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("bob_private_carol"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("secret_self_marker"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("bob_leak_marker"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("rejected_marker"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("pending_marker"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("expired_marker"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("dave_marker"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("raw-stmt-uuid-999"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("believes:"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("carol believes"), std::string::npos) << rendered;

    bool found_persona_title = false;
    for (const auto& blk : strict_cb.blocks) {
        if (blk.label == "persona") {
            EXPECT_EQ(blk.title, "## About carol");
            found_persona_title = true;
        }
    }
    EXPECT_TRUE(found_persona_title);

    // Without include_volatile, volatile statements are excluded at tick=0.
    WorkingSetParams consolidated_only = strict_p;
    consolidated_only.include_volatile = false;
    const std::string no_vol = build_working_set(*adapter, retriever, consolidated_only).render();
    EXPECT_EQ(no_vol.find("ally_engineer"), std::string::npos) << no_vol;

    // Legacy strict_holder_scope=false still reads PersonaContainer and renders ## About me.
    WorkingSetParams legacy_p;
    legacy_p.tenant_id = "default";
    legacy_p.agent_id = "alice";
    legacy_p.interlocutor = "carol";
    const auto legacy_cb = build_working_set(*adapter, retriever, legacy_p);
    const std::string legacy_rendered = legacy_cb.render();
    EXPECT_NE(legacy_rendered.find("## About me"), std::string::npos) << legacy_rendered;
    EXPECT_NE(legacy_rendered.find("secret_self_marker"), std::string::npos) << legacy_rendered;
    EXPECT_EQ(legacy_rendered.find("## About carol"), std::string::npos) << legacy_rendered;
}

TEST(WorkingSet, BoundedValidityCommonGroundFilterAndTomCrowding) {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    auto& conn = adapter->connection();

    auto insert_row = [&](const std::string& id, const std::string& holder,
                          const std::string& subj, const std::string& pred,
                          const std::string& obj, const std::string& observed,
                          const std::string& valid_from_sql, const std::string& valid_to_sql,
                          const std::string& perceived_by_json,
                          const std::string& object_kind = "str",
                          const std::string& provenance = "user_input",
                          double salience = 0.8) {
        const std::string sql =
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "valid_from,valid_to,salience,affect_json,activation,last_accessed,"
            "provenance,evidence_json,perceived_by_json,consolidation_state,"
            "review_status,nesting_depth,created_at,updated_at) VALUES("
            "?1,'default',?2,'first_person','cognizer',?3,?4,?5,?6,?7,'v1',"
            "'BELIEVES','POS',0.9,?8," + valid_from_sql + "," + valid_to_sql +
            ",?9,'{\"joy\":0.7}',0.0,?8,?10,'[]',?11,'consolidated','approved',0,?8,?8)";
        persistence::Stmt st(conn.raw(), sql.c_str());
        st.bind(id, holder, subj, pred, object_kind, obj, "h-" + id,
                observed, salience, provenance, perceived_by_json);
        st.step_done();
    };

    // P2 #6: Bounded validity interval [valid_from, valid_to) and observed_at <= as_of.
    insert_row("s-active-bounded", "bob", "alice", "status", "active_bounded_ok",
               "2026-06-01T00:00:00Z", "'2026-06-01T00:00:00Z'", "'2026-07-01T00:00:00Z'",
               R"(["alice","bob"])");
    insert_row("s-half-open-end", "bob", "alice", "note", "boundary_expired_no",
               "2026-06-01T00:00:00Z", "'2026-06-01T00:00:00Z'", "'2026-06-15T00:00:00Z'",
               R"(["alice","bob"])");
    insert_row("s-future-vf", "bob", "alice", "note", "future_vf_no",
               "2026-06-01T00:00:00Z", "'2026-06-20T00:00:00Z'", "NULL",
               R"(["alice","bob"])");
    insert_row("s-future-obs", "bob", "alice", "note", "future_obs_no",
               "2026-06-20T00:00:00Z", "NULL", "NULL",
               R"(["alice","bob"])");

    // P1 #2: Poisoned common_ground row referencing Alice's private statement must be dropped for Bob.
    insert_row("s-alice-priv", "alice", "secret", "code", "alice_vault_secret",
               "2026-06-01T00:00:00Z", "NULL", "NULL", R"(["alice"])");
    insert_row("s-shared-cg", "alice", "cafe", "meets_at", "shared_cafe_spot",
               "2026-06-01T00:00:00Z", "NULL", "NULL", R"(["alice","bob"])");
    conn.exec("UPDATE statements SET audience_authoritative=1 WHERE id='s-shared-cg'");
    {
        const std::string cg_ref = schema::common_ground_ref({"alice", "bob"});
        persistence::Stmt cg_ins(
            conn.raw(),
            "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
            "content_json,version,created_at,updated_at) VALUES("
            "'cg-c1','default','common_ground',?1,'{}',"
            "'{\"grounded\":[\"s-alice-priv\",\"s-shared-cg\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
            "1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z')");
        cg_ins.bind(cg_ref);
        cg_ins.step_done();
    }

    // P2 #7: 25 high-scoring tom_inferred rows for bob must not crowd out 1 real memory at recall_k=1.
    embedding::StubEmbeddingAdapter embedder(8);
    vector::SqliteBlobVectorIndex index;
    const auto query_vec = embedder.embed("real_memory_target").vector;
    for (int i = 0; i < 25; ++i) {
        const std::string tid = "s-tom-crowd-" + std::to_string(i);
        insert_row(tid, "bob", "alice", "believes", "raw-uuid-" + std::to_string(i),
                   "2026-06-02T00:00:00Z", "NULL", "NULL", R"(["bob"])",
                   "statement", "tom_inferred", 0.99);
        index.insert(conn, tid, "default", query_vec);
    }
    insert_row("s-bob-real-mem", "bob", "alice", "prefers", "real_memory_target",
               "2026-06-02T00:00:00Z", "NULL", "NULL", R"(["alice","bob"])",
               "str", "user_input", 0.6);
    auto lower_vec = query_vec;
    for (float& x : lower_vec) x *= 0.8f;
    index.insert(conn, "s-bob-real-mem", "default", lower_vec);

    retrieval::SemanticRetriever retriever(*adapter, embedder, index);
    WorkingSetParams p;
    p.tenant_id = "default";
    p.agent_id = "bob";
    p.interlocutor = "alice";
    p.goal = "real_memory_target";
    p.recall_k = 1;
    p.include_volatile = true;
    p.strict_holder_scope = true;
    p.as_of = "2026-06-15T00:00:00Z";

    const std::string rendered = build_working_set(*adapter, retriever, p).render();
    EXPECT_NE(rendered.find("active_bounded_ok"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("boundary_expired_no"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("future_vf_no"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("future_obs_no"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("shared_cafe_spot"), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("alice_vault_secret"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("real_memory_target"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("## Current tone"), std::string::npos) << rendered;
}

TEST(WorkingSet, StrictWorkingSetRendersPolarityAndEvaluatesHistoricalCommitmentsAtAsOf) {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    auto& conn = adapter->connection();

    auto insert_stmt = [&](const std::string& id, const std::string& holder,
                           const std::string& subj, const std::string& pred,
                           const std::string& obj, const std::string& pol,
                           const std::string& observed, const std::string& pb_json,
                           const std::string& affect_json = "{}") {
        persistence::Stmt st(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES("
            "?1,'default',?2,'first_person','cognizer',?3,?4,'str',?5,?6,'v1',"
            "'BELIEVES',?7,0.9,?8,0.8,?9,0.0,?8,'user_input','[]',?10,"
            "'consolidated','approved',0,?8,?8)");
        st.bind(id, holder, subj, pred, obj, "h-" + id, pol, observed, affect_json, pb_json);
        st.step_done();
    };

    // P1 #11: Negated & unknown statements across persona, common_ground, and relevant_memories.
    insert_stmt("s-neg-mem", "bob", "bob", "likes", "tea", "neg",
                "2026-06-01T00:00:00.500000Z", R"(["alice","bob"])");
    insert_stmt("s-unk-cg", "alice", "alice", "trusts", "rumor", "unknown",
                "2026-06-01T00:00:00Z", R"(["alice","bob"])");
    conn.exec("UPDATE statements SET audience_authoritative=1 WHERE id='s-unk-cg'");
    insert_stmt("s-neg-pers", "bob", "alice", "prefers", "spicy_food", "neg",
                "2026-06-01T00:00:00Z", R"(["bob"])");
    // Future-observed statement whose affect (anger=0.9) and text must stay hidden at T1 = .4Z,
    // and submillisecond gate (.000400Z vs .000100Z) must distinguish instants.
    insert_stmt("s-fut-subms", "bob", "bob", "likes", "future_subms_marker", "pos",
                "2026-06-01T00:00:00.000400Z", R"(["alice","bob"])", R"({"anger":0.9})");
    // Future commitment created at T_fut, and past commitment settled later at T_settled.
    insert_stmt("s-cmt-past", "bob", "alice", "promises", "past_task", "pos",
                "2026-06-01T00:00:00Z", R"(["bob"])");
    insert_stmt("s-cmt-fut", "bob", "alice", "promises", "future_task", "pos",
                "2026-06-10T00:00:00Z", R"(["bob"])");
    conn.exec(
        "INSERT INTO commitments(tenant_id,stmt_id,state,broken_count,deadline,created_at,updated_at) VALUES"
        "('default','s-cmt-past','FULFILLED',0,'2026-06-05T00:00:00Z','2026-06-01T00:00:00Z','2026-06-08T00:00:00Z'),"
        "('default','s-cmt-fut','ACTIVE',0,'2026-06-20T00:00:00Z','2026-06-10T00:00:00Z','2026-06-10T00:00:00Z')");
    conn.exec(
        "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,spec_json,status,created_at) VALUES"
        "('tr-past','s-cmt-past','default','time','{\"at\":\"2026-06-06T00:00:00Z\"}','fired','2026-06-01T00:00:00Z')");
    {
        persistence::Stmt p_ins(
            conn.raw(),
            "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
            "content_json,version,created_at,updated_at) VALUES"
            "('pers-bob','default','persona','bob','{}','{\"traits\":[\"s-neg-pers\"],\"preferences\":[],\"habits\":[]}',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('cg-ab','default','common_ground',?1,'{}','{\"grounded\":[\"s-unk-cg\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z')");
        p_ins.bind(schema::common_ground_ref({"alice", "bob"}));
        p_ins.step_done();
    }

    embedding::StubEmbeddingAdapter embedder(8);
    vector::SqliteBlobVectorIndex index;
    index.insert(conn, "s-neg-mem", "default", embedder.embed("tea").vector);
    index.insert(conn, "s-fut-subms", "default", embedder.embed("tea").vector);

    retrieval::SemanticRetriever retriever(*adapter, embedder, index);
    WorkingSetParams p;
    p.tenant_id = "default";
    p.agent_id = "bob";
    p.interlocutor = "alice";
    p.goal = "tea";
    p.recall_k = 5;
    p.include_volatile = true;
    p.strict_holder_scope = true;
    p.as_of = "2026-06-01T00:00:00.000100Z";

    // At T = 00:00:00.000100Z: future submillisecond row (.000400Z) & half-sec neg (.5Z) NOT yet observed!
    const std::string early = build_working_set(*adapter, retriever, p).render();
    EXPECT_EQ(early.find("future_subms_marker"), std::string::npos) << early;
    EXPECT_EQ(early.find("anger"), std::string::npos) << early;

    // At T = 2026-06-02T00:00:00Z: negative polarity renders NOT (...), unknown renders UNKNOWN (...),
    // s-cmt-past is STILL pending (not yet fulfilled at 06-08 and not yet fired at 06-06), future_task absent.
    p.as_of = "2026-06-02T00:00:00Z";
    const std::string at_june2 = build_working_set(*adapter, retriever, p).render();
    EXPECT_NE(at_june2.find("NOT (bob likes tea)"), std::string::npos) << at_june2;
    EXPECT_NE(at_june2.find("UNKNOWN (alice trusts rumor)"), std::string::npos) << at_june2;
    EXPECT_NE(at_june2.find("NOT (prefers: spicy_food)"), std::string::npos) << at_june2;
    EXPECT_NE(at_june2.find("## Pending commitments"), std::string::npos) << at_june2;
    EXPECT_NE(at_june2.find("- alice promises past_task"), std::string::npos) << at_june2;
    EXPECT_EQ(at_june2.find("DUE"), std::string::npos) << at_june2;
    EXPECT_EQ(at_june2.find("future_task"), std::string::npos) << at_june2;

    // At T = 2026-06-07T00:00:00Z: s-cmt-past IS fired (06-06 <= 06-07 < settled 06-08) -> DUE!
    p.as_of = "2026-06-07T00:00:00Z";
    const std::string at_june7 = build_working_set(*adapter, retriever, p).render();
    EXPECT_NE(at_june7.find("## Pending commitments"), std::string::npos) << at_june7;
    EXPECT_NE(at_june7.find("DUE: alice promises past_task"), std::string::npos) << at_june7;

    // At T = 2026-06-09T00:00:00Z: s-cmt-past is settled (06-08), s-cmt-fut not created yet -> no pending commitments!
    p.as_of = "2026-06-09T00:00:00Z";
    const std::string at_june9 = build_working_set(*adapter, retriever, p).render();
    EXPECT_EQ(at_june9.find("## Pending commitments"), std::string::npos) << at_june9;
    EXPECT_EQ(at_june9.find("future_task"), std::string::npos) << at_june9;
}

TEST(WorkingSet, NegativeCommitmentTransitionsGroundingActsIncludeVolatileAndHolderCutoff) {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    auto& conn = adapter->connection();

    auto insert_stmt = [&](const std::string& id, const std::string& holder,
                           const std::string& subj, const std::string& pred,
                           const std::string& obj, const std::string& pol,
                           const std::string& state, const std::string& observed,
                           const std::string& pb_json, int auth = 1) {
        persistence::Stmt st(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,audience_authoritative,consolidation_state,review_status,"
            "nesting_depth,created_at,updated_at) VALUES("
            "?1,'default',?2,'first_person','cognizer',?3,?4,'str',?5,?6,'v1',"
            "'COMMITS',?7,0.9,?8,0.8,'{}',0.0,?8,'user_input','[]',?9,?10,?11,"
            "'approved',0,?8,?8)");
        st.bind(id, holder, subj, pred, obj, "h-" + id, pol, observed, pb_json, auth, state);
        st.step_done();
    };

    // P1 #9: Negative commitment with fired_at trigger at 06-03 and state transitions over time.
    insert_stmt("c-neg", "bob", "alice", "promises", "share secret key", "neg",
                "consolidated", "2026-06-01T00:00:00Z", R"(["bob"])");
    prospective::CommitmentEngine ce(*adapter);
    ce.create_from_statement(conn, "c-neg", "default", "2026-06-05T00:00:00Z", "2026-06-01T00:00:00Z");
    conn.exec(
        "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,spec_json,status,fired_at,created_at) "
        "VALUES('tr-neg','c-neg','default','time','{\"at\":\"2026-06-03T00:00:00Z\"}','fired','2026-06-03T00:00:00Z','2026-06-01T00:00:00Z')");
    ce.on_deadline_expired(conn, "c-neg", "default", "2026-06-06T00:00:00Z");  // -> BROKEN

    insert_stmt("c-reneg", "bob", "alice", "promises", "review draft", "pos",
                "consolidated", "2026-06-08T00:00:00Z", R"(["bob"])");
    EXPECT_TRUE(ce.renegotiate(conn, "c-neg", "c-reneg", "default", "2026-06-08T00:00:00Z"));

    // P2 #6: Historical common_ground via grounding_acts (acknowledged at 06-02, superseded at 06-07).
    insert_stmt("s-cg-act", "alice", "port", "opens", "north_gate", "pos",
                "consolidated", "2026-06-01T00:00:00Z", R"(["alice","bob"])", 1);
    {
        persistence::Stmt cg(
            conn.raw(),
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,"
            "grounded_at,created_at,updated_at) VALUES("
            "'cg-act-row','default','s-cg-act','grounded',?1,'2026-06-02T00:00:00Z',"
            "'2026-06-01T00:00:00Z','2026-06-07T00:00:00Z')");
        cg.bind(schema::common_ground_parties_json({"alice", "bob"}));
        cg.step_done();
        conn.exec(
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
            "('ga-1','default','cg-act-row','s-cg-act','acknowledge','bob','2026-06-02T00:00:00Z'),"
            "('ga-2','default','cg-act-row','s-cg-act','supersede','alice','2026-06-07T00:00:00Z')");
    }

    // P2 #7 + 0042 use_holder_cutoff: volatile memory observed at 06-15.
    insert_stmt("s-vol-cut", "bob", "bob", "likes", "volatile_espresso", "pos",
                "volatile", "2026-06-15T00:00:00Z", R"(["bob"])");
    embedding::StubEmbeddingAdapter embedder(8);
    vector::SqliteBlobVectorIndex index;
    index.insert(conn, "s-vol-cut", "default", embedder.embed("volatile_espresso").vector);
    conn.exec(
        "INSERT INTO holder_read_cutoffs(tenant_id,holder_id,cutoff_ts) "
        "VALUES('default','bob','2026-06-20T00:00:00Z')");

    retrieval::SemanticRetriever retriever(*adapter, embedder, index);
    WorkingSetParams p;
    p.tenant_id = "default";
    p.agent_id = "bob";
    p.interlocutor = "alice";
    p.goal = "volatile_espresso";
    p.recall_k = 5;
    p.include_volatile = false;
    p.strict_holder_scope = true;

    // At 06-04: negative commitment is fired+ACTIVE -> DUE: NOT (...); common_ground act acknowledged -> north_gate visible!
    p.as_of = "2026-06-04T00:00:00Z";
    const std::string at_04 = build_working_set(*adapter, retriever, p).render();
    EXPECT_NE(at_04.find("DUE: NOT (alice promises share secret key)"), std::string::npos) << at_04;
    EXPECT_NE(at_04.find("north_gate"), std::string::npos) << at_04;
    EXPECT_EQ(at_04.find("volatile_espresso"), std::string::npos) << at_04;

    // At 06-07: c-neg became BROKEN at 06-06; c-reneg not created yet until 06-08; s-cg-act superseded at 06-07 -> both hidden!
    p.as_of = "2026-06-07T00:00:00Z";
    const std::string at_07 = build_working_set(*adapter, retriever, p).render();
    EXPECT_EQ(at_07.find("share secret key"), std::string::npos) << at_07;
    EXPECT_EQ(at_07.find("review draft"), std::string::npos) << at_07;
    EXPECT_EQ(at_07.find("north_gate"), std::string::npos) << at_07;

    // At 06-09: c-reneg ACTIVE -> appears; include_volatile=false hides s-vol-cut even with use_holder_cutoff=true;
    // include_volatile=true + use_holder_cutoff=true reveals 06-15 s-vol-cut despite as_of=06-09!
    p.as_of = "2026-06-09T00:00:00Z";
    const std::string at_09 = build_working_set(*adapter, retriever, p).render();
    EXPECT_NE(at_09.find("review draft"), std::string::npos) << at_09;
    p.use_holder_cutoff = true;
    EXPECT_EQ(build_working_set(*adapter, retriever, p).render().find("volatile_espresso"), std::string::npos);
    p.include_volatile = true;
    EXPECT_NE(build_working_set(*adapter, retriever, p).render().find("volatile_espresso"), std::string::npos);
}

TEST(WorkingSet, NonStrictFiltersMaterializedCgAndStrictIgnoresFutureRepairAndMissingContainer) {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);
    embedding::StubEmbeddingAdapter embedder(8);
    vector::SqliteBlobVectorIndex index;
    retrieval::SemanticRetriever retriever(*adapter, embedder, index);

    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-ws-cg','default','user_provided','store','standard','public','ws-cg','facade','1','1',0,'[]',1,'hwscg','keep','2026-06-01T00:00:00Z');"
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-ws-leg','default','alice','first_person','cognizer','port','opens','str','legacy_dock','h1','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('s-ws-nt','default','alice','first_person','cognizer','port','closes','str','stale_cg_secret','h2','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[{\"engram_ref\":\"eng-ws-cg\"}]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
        "('cg-ws-leg','default','s-ws-leg','suspected_diverge','[\"alice\",\"bob\"]','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z','2026-06-05T00:00:00Z'),"
        "('cg-ws-nt','default','s-ws-nt','grounded','[\"alice\",\"bob\"]','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
        "('ga-ws-fut','default','cg-ws-leg','s-ws-leg','repair','bob','2026-06-05T00:00:00Z');");

    // Strict historical mode at day 3 ignores day-5 repair act!
    WorkingSetParams strict_p;
    strict_p.tenant_id = "default";
    strict_p.agent_id = "bob";
    strict_p.interlocutor = "alice";
    strict_p.goal = "port";
    strict_p.as_of = "2026-06-03T00:00:00Z";
    strict_p.strict_holder_scope = true;
    EXPECT_NE(build_working_set(*adapter, retriever, strict_p).render().find("legacy_dock"), std::string::npos);

    // Non-strict mode: missing container for unknown::alice must NOT throw;
    // materialized container must filter explicit_not_told entries without needing rebuild!
    WorkingSetParams missing_p = strict_p;
    missing_p.strict_holder_scope = false;
    missing_p.agent_id = "none";
    missing_p.interlocutor = "none";
    EXPECT_NO_THROW((void)build_working_set(*adapter, retriever, missing_p));

    neocortex::CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    frontier.record_explicit_negation("default", "bob", "s-ws-nt", "eng-ws-cg", "2026-06-03T00:00:00Z", conn);

    WorkingSetParams non_strict_p = strict_p;
    non_strict_p.strict_holder_scope = false;
    non_strict_p.as_of = "2026-06-03T00:00:00Z";
    const std::string rendered = build_working_set(*adapter, retriever, non_strict_p).render();
    EXPECT_EQ(rendered.find("stale_cg_secret"), std::string::npos) << rendered;

    // P1 #4: Non-strict build_working_set omits materialized common-ground entries once valid_to expires!
    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "valid_to,salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-ws-exp','default','alice','first_person','cognizer','port','opens','str','expired_schedule',"
        "'h-exp','v1','believes','pos',0.9,'2026-06-01T00:00:00Z','2026-06-04T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
        "('cg-ws-exp','default','s-ws-exp','grounded','[\"alice\",\"bob\"]',"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');");
    cg.rebuild(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    non_strict_p.as_of = "2026-06-03T00:00:00Z";
    EXPECT_NE(build_working_set(*adapter, retriever, non_strict_p).render().find("expired_schedule"),
              std::string::npos);
    non_strict_p.as_of = "2026-06-05T00:00:00Z";
    EXPECT_EQ(build_working_set(*adapter, retriever, non_strict_p).render().find("expired_schedule"),
              std::string::npos);

    // P2 #13: Live mode (empty p.as_of) still shows DUE for legacy fired trigger without fired_at/at.
    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('c-ws-live','default','bob','first_person','cognizer','bob','promises','str','live_legacy_task',"
        "'h-clive','v1','COMMITS','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');");
    prospective::CommitmentEngine ce(*adapter);
    ce.create_from_statement(conn, "c-ws-live", "default", "2026-06-02T00:00:00Z", "2026-06-01T00:00:00Z");
    conn.exec(
        "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,spec_json,status,fired_at,created_at) "
        "VALUES('tr-ws-live','c-ws-live','default','time','{}','fired',NULL,'2026-06-01T00:00:00Z')");
    WorkingSetParams live_p;
    live_p.tenant_id = "default";
    live_p.agent_id = "bob";
    live_p.goal = "live_legacy_task";
    live_p.as_of = "";
    const std::string live_rendered = build_working_set(*adapter, retriever, live_p).render();
    EXPECT_NE(live_rendered.find("DUE:"), std::string::npos) << live_rendered;
    EXPECT_NE(live_rendered.find("live_legacy_task"), std::string::npos) << live_rendered;

    // P2 #11: Omitting as_of still excludes expired (valid_to < now) and future (valid_from > now)
    // commitments in BOTH strict and non-strict working sets, while keeping valid DUE reminders!
    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "valid_from,valid_to,salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('c-ws-exp-live','default','bob','first_person','cognizer','bob','promises','str','expired_live_task',"
        "'h-cexp','v1','COMMITS','pos',0.9,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z','2026-06-02T00:00:00Z',"
        "0.8,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','[\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('c-ws-fut-live','default','bob','first_person','cognizer','bob','promises','str','future_live_task',"
        "'h-cfut','v1','COMMITS','pos',0.9,'2026-06-01T00:00:00Z','2099-01-01T00:00:00Z',NULL,"
        "0.8,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','[\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');");
    ce.create_from_statement(conn, "c-ws-exp-live", "default", "2026-06-03T00:00:00Z", "2026-06-01T00:00:00Z");
    ce.create_from_statement(conn, "c-ws-fut-live", "default", "2099-02-01T00:00:00Z", "2026-06-01T00:00:00Z");
    for (bool strict : {false, true}) {
        WorkingSetParams lp = live_p;
        lp.strict_holder_scope = strict;
        const std::string out_live = build_working_set(*adapter, retriever, lp).render();
        EXPECT_NE(out_live.find("DUE: bob promises live_legacy_task"), std::string::npos) << out_live;
        EXPECT_EQ(out_live.find("expired_live_task"), std::string::npos) << out_live;
        EXPECT_EQ(out_live.find("future_live_task"), std::string::npos) << out_live;
    }

    // P1 #4: Non-strict working_set with day-4 assert, day-5 ack + rebuild omits on day-2,
    // and after day-6 withdrawal + rebuild STILL includes on day-5!
    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-ws-hist-cg','default','alice','first_person','cognizer','port','opens','str','round6_hist_pier',"
        "'h-hcg','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');");
    tom::CommonGroundWriter cgw(*adapter);
    const std::string hist_cg_id = cgw.assert_(
        conn, "default", "s-ws-hist-cg", {"alice", "bob"}, "2026-06-04T00:00:00Z");
    cgw.acknowledge(conn, hist_cg_id, "bob", "2026-06-05T00:00:00Z");
    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");

    non_strict_p.as_of = "2026-06-02T00:00:00Z";
    EXPECT_EQ(build_working_set(*adapter, retriever, non_strict_p).render().find("round6_hist_pier"),
              std::string::npos);

    cgw.withdraw(conn, hist_cg_id, "alice", "2026-06-06T00:00:00Z");
    cg.rebuild(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");
    non_strict_p.as_of = "2026-06-05T12:00:00Z";
    EXPECT_NE(build_working_set(*adapter, retriever, non_strict_p).render().find("round6_hist_pier"),
              std::string::npos);
}

TEST(WorkingSet, LiveModeChronologicalCgMaterializedLegacyAndFutureFiredAtTrigger) {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    auto& conn = adapter->connection();
    embedding::StubEmbeddingAdapter embedder(8);
    vector::SqliteBlobVectorIndex index;
    retrieval::SemanticRetriever retriever(*adapter, embedder, index);

    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-ws-late-ack','default','alice','first_person','cognizer','port','opens','str','late_ack_pier',"
        "'h-la','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('s-ws-mat-leg','default','alice','first_person','cognizer','ferry','runs','str','legacy_mat_ferry',"
        "'h-ml','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('s-ws-unack-other','default','alice','first_person','cognizer','dock','closes','str','unrelated_draft',"
        "'h-uo','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('c-ws-fut-trig','default','bob','first_person','cognizer','alice','promises','str','future_fired_task',"
        "'h-ft','v1','COMMITS','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('c-ws-null-trig','default','bob','first_person','cognizer','alice','promises','str','legacy_null_fired_task',"
        "'h-nt','v1','COMMITS','pos',0.9,'2026-06-01T00:00:00Z',0.8,'{}',0.0,"
        "'2026-06-01T00:00:00Z','user_input','[]','[\"bob\"]',1,'consolidated','approved',0,"
        "'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');");

    // Additional P2 #2: day-4 repair + late day-3 ack + rebuild stays excluded from omitted-as_of working set!
    tom::CommonGroundWriter cgw(*adapter);
    const std::string cg_late_id = cgw.assert_(
        conn, "default", "s-ws-late-ack", {"alice", "bob"}, "2026-06-01T00:00:00Z");
    cgw.repair(conn, cg_late_id, "bob", "2026-06-04T00:00:00Z");
    cgw.acknowledge(conn, cg_late_id, "bob", "2026-06-03T00:00:00Z");

    // Additional P2 #3: materialized-only day-2 grounded row + unrelated day-5 assert in same scope.
    {
        persistence::Stmt ins_c(
            conn.raw(),
            "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
            "content_json,version,created_at,updated_at) VALUES("
            "'cg-ws-mat-leg','default','common_ground',?1,'{}',"
            "'{\"grounded\":[\"s-ws-mat-leg\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
            "1,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z')");
        ins_c.bind(schema::common_ground_ref({"alice", "bob"}));
        ins_c.step_done();
    }
    (void)cgw.assert_(conn, "default", "s-ws-unack-other", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    // Additional P2 #4: future fired_at trigger must NOT show DUE when as_of is omitted,
    // while legacy NULL fired_at still shows DUE!
    prospective::CommitmentEngine ce(*adapter);
    ce.create_from_statement(conn, "c-ws-fut-trig", "default", "2026-06-10T00:00:00Z", "2026-06-01T00:00:00Z");
    ce.create_from_statement(conn, "c-ws-null-trig", "default", "2026-06-10T00:00:00Z", "2026-06-01T00:00:00Z");
    conn.exec(
        "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,spec_json,status,fired_at,created_at) VALUES"
        "('tr-fut-trig','c-ws-fut-trig','default','event','{}','fired','2099-01-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('tr-null-trig','c-ws-null-trig','default','time','{}','fired',NULL,'2026-06-01T00:00:00Z');");

    for (bool strict : {false, true}) {
        WorkingSetParams wp;
        wp.tenant_id = "default";
        wp.agent_id = "bob";
        wp.interlocutor = "alice";
        wp.as_of = "";
        wp.strict_holder_scope = strict;
        const std::string out = build_working_set(*adapter, retriever, wp).render();
        EXPECT_EQ(out.find("late_ack_pier"), std::string::npos) << out;
        EXPECT_NE(out.find("legacy_mat_ferry"), std::string::npos) << out;
        EXPECT_NE(out.find("DUE: alice promises legacy_null_fired_task"), std::string::npos) << out;
        EXPECT_NE(out.find("- alice promises future_fired_task"), std::string::npos) << out;
        EXPECT_EQ(out.find("DUE: alice promises future_fired_task"), std::string::npos) << out;
    }

    // Additional P2 #3: rebuild preserves materialized-only day-2 schedule in containers.content_json,
    // and non-strict working_set STILL returns it on day 2!
    const std::string cg_ref = schema::common_ground_ref({"alice", "bob"});
    neocortex::CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", cg_ref, "2026-06-05T00:00:00Z");
    {
        persistence::Stmt q(
            conn.raw(),
            "SELECT content_json FROM containers "
            "WHERE tenant_id='default' AND kind='common_ground' AND holder_id=?1 LIMIT 1");
        q.bind(cg_ref);
        ASSERT_TRUE(q.step_row());
        const std::string cj = persistence::detail::column_text_exact(q.raw(), 0);
        EXPECT_NE(cj.find("s-ws-mat-leg"), std::string::npos) << cj;
        EXPECT_NE(cj.find("s-ws-unack-other"), std::string::npos) << cj;
    }
    WorkingSetParams d2_wp;
    d2_wp.tenant_id = "default";
    d2_wp.agent_id = "bob";
    d2_wp.interlocutor = "alice";
    d2_wp.as_of = "2026-06-02T00:00:00Z";
    d2_wp.strict_holder_scope = false;
    const std::string d2_out = build_working_set(*adapter, retriever, d2_wp).render();
    EXPECT_NE(d2_out.find("legacy_mat_ferry"), std::string::npos) << d2_out;
    EXPECT_EQ(d2_out.find("unrelated_draft"), std::string::npos) << d2_out;
}

TEST(WorkingSet, ReassertSameStatementOnMaterializedLegacyContainerMatchesDirectRead) {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    embedding::StubEmbeddingAdapter emb(8);
    vector::SqliteBlobVectorIndex idx;
    retrieval::SemanticRetriever retriever(*adapter, emb, idx);

    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
        "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-ws-reassert','default','alice','first_person','cognizer','bob','knows','str','same_ferry_schedule',"
        "'h-ws-re','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z',"
        "'user_input','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,content_json,version,created_at,updated_at) VALUES"
        "('c-ws-re','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-ws-reassert\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "1,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z');");

    tom::CommonGroundWriter writer(*adapter);
    (void)writer.assert_(conn, "default", "s-ws-reassert", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    auto check_both = [&]() {
        for (bool strict : {false, true}) {
            WorkingSetParams d2;
            d2.tenant_id = "default";
            d2.agent_id = "bob";
            d2.interlocutor = "alice";
            d2.as_of = "2026-06-02T00:00:00Z";
            d2.strict_holder_scope = strict;
            const std::string out_d2 = build_working_set(*adapter, retriever, d2).render();
            EXPECT_NE(out_d2.find("same_ferry_schedule"), std::string::npos) << "strict=" << strict;

            WorkingSetParams d5 = d2;
            d5.as_of = "2026-06-05T00:00:00Z";
            const std::string out_d5 = build_working_set(*adapter, retriever, d5).render();
            EXPECT_EQ(out_d5.find("same_ferry_schedule"), std::string::npos) << "strict=" << strict;
        }
    };

    check_both();
    neocortex::CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", schema::common_ground_ref({"alice", "bob"}), "2026-06-05T00:00:00Z");
    check_both();
}

TEST(WorkingSet, MaintenanceRebuildBeforeReassertionAtSameTimestampPreservesDay2InBothModes) {
    // Round 9 Finding #6: Maintenance rebuild(D5) BEFORE assert_(D5) + second rebuild(D5)
    // preserves D2 grounded in BOTH strict and non-strict working_set modes!
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    embedding::StubEmbeddingAdapter emb(8);
    vector::SqliteBlobVectorIndex idx;
    retrieval::SemanticRetriever retriever(*adapter, emb, idx);

    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-ws-maint','default','alice','first_person','cognizer','bob','knows','str','maint_ferry_schedule',"
        "'h-ws-maint','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z',"
        "'user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,content_json,version,created_at,updated_at) VALUES"
        "('c-ws-maint','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-ws-maint\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "1,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z');");

    const std::string ref = schema::common_ground_ref({"alice", "bob"});
    neocortex::CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", ref, "2026-06-05T00:00:00Z");

    tom::CommonGroundWriter writer(*adapter);
    (void)writer.assert_(conn, "default", "s-ws-maint", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    auto check_both = [&]() {
        for (bool strict : {false, true}) {
            WorkingSetParams d2;
            d2.tenant_id = "default";
            d2.agent_id = "bob";
            d2.interlocutor = "alice";
            d2.as_of = "2026-06-02T00:00:00Z";
            d2.strict_holder_scope = strict;
            const std::string out_d2 = build_working_set(*adapter, retriever, d2).render();
            EXPECT_NE(out_d2.find("maint_ferry_schedule"), std::string::npos) << "strict=" << strict;

            WorkingSetParams d5 = d2;
            d5.as_of = "2026-06-05T00:00:00Z";
            const std::string out_d5 = build_working_set(*adapter, retriever, d5).render();
            EXPECT_EQ(out_d5.find("maint_ferry_schedule"), std::string::npos) << "strict=" << strict;
        }
    };

    check_both();
    cg.rebuild(conn, "default", ref, "2026-06-05T00:00:00Z");
    check_both();
    cg.rebuild(conn, "default", ref, "2026-06-06T00:00:00Z");
    check_both();
}

TEST(WorkingSet, Round9MaintenanceRebuildWithoutLegacyMatSurvivesRound10Reassertion) {
    // Round 10 P2 #7: Simulated Round 9 D5 maintenance rebuild (NO legacy_materialized,
    // created_at=D2, updated_at=D5) -> Round 10 D5 reassertion -> second D5 rebuild
    // preserves D2 grounded in BOTH strict and non-strict working_set modes!
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    embedding::StubEmbeddingAdapter emb(8);
    vector::SqliteBlobVectorIndex idx;
    retrieval::SemanticRetriever retriever(*adapter, emb, idx);

    conn.exec(
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,"
        "audience_authoritative,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-ws-r9-leg','default','alice','first_person','cognizer','bob','knows','str','r9_maint_ferry',"
        "'h-ws-r9','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z',"
        "'user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('s-ws-r10-fresh','default','alice','first_person','cognizer','bob','knows','str','r10_fresh_unack',"
        "'h-ws-r10','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z',"
        "'user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,content_json,version,created_at,updated_at) VALUES"
        "('c-ws-r9','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-ws-r9-leg\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "2,'2026-06-02T00:00:00Z','2026-06-05T00:00:00Z');");

    tom::CommonGroundWriter writer(*adapter);
    (void)writer.assert_(conn, "default", "s-ws-r9-leg", {"alice", "bob"}, "2026-06-05T00:00:00Z");
    (void)writer.assert_(conn, "default", "s-ws-r10-fresh", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    const std::string ref = schema::common_ground_ref({"alice", "bob"});
    neocortex::CommonGroundContainer cg(*adapter);

    auto check_both = [&]() {
        for (bool strict : {false, true}) {
            WorkingSetParams d2;
            d2.tenant_id = "default";
            d2.agent_id = "bob";
            d2.interlocutor = "alice";
            d2.as_of = "2026-06-02T00:00:00Z";
            d2.strict_holder_scope = strict;
            const std::string out_d2 = build_working_set(*adapter, retriever, d2).render();
            EXPECT_NE(out_d2.find("r9_maint_ferry"), std::string::npos) << "strict=" << strict;
            EXPECT_EQ(out_d2.find("r10_fresh_unack"), std::string::npos) << "strict=" << strict;

            WorkingSetParams d5 = d2;
            d5.as_of = "2026-06-05T00:00:00Z";
            const std::string out_d5 = build_working_set(*adapter, retriever, d5).render();
            EXPECT_EQ(out_d5.find("r9_maint_ferry"), std::string::npos) << "strict=" << strict;
        }
    };

    check_both();
    cg.rebuild(conn, "default", ref, "2026-06-05T00:00:00Z");
    check_both();
    cg.rebuild(conn, "default", ref, "2026-06-06T00:00:00Z");
    check_both();
}

}  // namespace starling::hippocampus
