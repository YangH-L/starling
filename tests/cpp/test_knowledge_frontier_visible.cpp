#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/sqlite_handles.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <stdexcept>
#include <string>

using starling::cognizer::KnowledgeFrontier;
using starling::persistence::SqliteAdapter;

TEST(KnowledgeFrontierVisible, EmptyWhenNothingRecorded) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    auto v = frontier.visible_engrams_at(
        "default", "alice", "2026-05-26T10:00:00Z");
    EXPECT_TRUE(v.empty());
}

TEST(KnowledgeFrontierVisible, PresenceLogContributes) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    frontier.record_presence_from_statement(
        "default", {"alice"}, "engram-A",
        "2026-05-26T09:00:00Z", adapter->connection());
    auto v = frontier.visible_engrams_at(
        "default", "alice", "2026-05-26T10:00:00Z");
    EXPECT_EQ(v.size(), 1u);
    EXPECT_TRUE(v.count("engram-A"));
}

TEST(KnowledgeFrontierVisible, FiveWayUnionExcept) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    auto& conn = adapter->connection();

    // 1: presence_log
    frontier.record_presence_from_statement(
        "default", {"alice"}, "engram-presence",
        "2026-05-26T09:00:00Z", conn);
    // 2: explicit_told
    frontier.record_explicit_told(
        "default", {"alice"}, "stmt-told", "engram-told",
        "2026-05-26T09:00:00Z", conn);
    // 3: accessible_source
    frontier.record_accessible_source(
        "default", "alice", "slack_adapter", "engram-source",
        "2026-05-26T09:00:00Z", conn);
    // 4: membership doesn't carry source_engram_id (it's group-level, not
    //    engram-level) — skip for engram visibility tests; metadata records
    //    membership itself.

    // 5: explicit_not_told blocks engram-source-blocked
    frontier.record_explicit_told(
        "default", {"alice"}, "stmt-blocked", "engram-source-blocked",
        "2026-05-26T09:00:00Z", conn);
    frontier.record_explicit_negation(
        "default", "alice", "stmt-blocked", "engram-source-blocked",
        "2026-05-26T09:30:00Z", conn);

    auto v = frontier.visible_engrams_at(
        "default", "alice", "2026-05-26T10:00:00Z");
    EXPECT_TRUE(v.count("engram-presence"));
    EXPECT_TRUE(v.count("engram-told"));
    EXPECT_TRUE(v.count("engram-source"));
    EXPECT_FALSE(v.count("engram-source-blocked")) << "explicit_not_told must subtract";
}

TEST(KnowledgeFrontierVisible, AsOfFiltersOutLaterRecords) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    frontier.record_presence_from_statement(
        "default", {"alice"}, "engram-late",
        "2026-05-26T15:00:00Z", adapter->connection());
    auto v = frontier.visible_engrams_at(
        "default", "alice", "2026-05-26T10:00:00Z");
    EXPECT_TRUE(v.empty());
}

TEST(KnowledgeFrontierVisible, TenantIsolation) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    frontier.record_presence_from_statement(
        "tenant-a", {"alice"}, "engram-1",
        "2026-05-26T09:00:00Z", adapter->connection());
    auto v_b = frontier.visible_engrams_at(
        "tenant-b", "alice", "2026-05-26T10:00:00Z");
    EXPECT_TRUE(v_b.empty()) << "cross-tenant must isolate";
}

TEST(KnowledgeFrontierVisible, GroupPrepareErrorsAreNotEmptyKnowledge) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    sqlite3_set_authorizer(adapter->connection().raw(),
        [](void*, int action, const char*, const char*, const char*, const char*) {
            return action == SQLITE_READ ? SQLITE_DENY : SQLITE_OK;
        }, nullptr);
    EXPECT_THROW((void)frontier.get_group_members_at("default", "alice", "2099"),
                 starling::persistence::SqliteError);
    EXPECT_THROW((void)frontier.group_members_at("default", "group", "2099"),
                 starling::persistence::SqliteError);
    sqlite3_set_authorizer(adapter->connection().raw(), nullptr, nullptr);
}

TEST(KnowledgeFrontierVisible, InterruptedVisibilityDoesNotReturnPartialSet) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    frontier.record_presence_from_statement("default", {"alice"}, "eng", "2026-05-26T09:00:00Z", adapter->connection());
    sqlite3_progress_handler(adapter->connection().raw(), 1, [](void*) { return 1; }, nullptr);
    EXPECT_THROW((void)frontier.visible_engrams_at("default", "alice", "2099-01-01T00:00:00Z"),
                 starling::persistence::SqliteError);
    sqlite3_progress_handler(adapter->connection().raw(), 0, nullptr, nullptr);
}

TEST(KnowledgeFrontierVisible, OversizedBindIsNotSilentlyIgnored) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    sqlite3_limit(adapter->connection().raw(), SQLITE_LIMIT_LENGTH, 1000);
    EXPECT_THROW((void)frontier.visible_engrams_at(std::string(1001, 'x'), "alice", "2099-01-01T00:00:00Z"),
                 starling::persistence::SqliteError);
}

TEST(KnowledgeFrontierVisible, TenantNamedAccessibleSourceRequiresTimelyWitness) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    KnowledgeFrontier frontier(*adapter);

    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-delayed','default','user_provided','store','standard','public',"
        "'src-d','facade','1','1',0,'[]',1,'deadbeef','keep','2026-06-01T00:00:00Z')");
    conn.exec(
        "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,source_engram_id,"
        "fact_kind,asserted_at,metadata_json) VALUES"
        "('legacy-def-grant','default','default',NULL,'eng-delayed','accessible_source',"
        "'2026-06-01T00:00:00Z','{}')");
    // Witness for cognizer='default' arrives ONLY at T2 = 2026-06-10.
    frontier.record_presence_from_statement(
        "default", {"default"}, "eng-delayed", "2026-06-10T00:00:00Z", conn);

    // At T = 2026-06-05 ([T1, T2)), future T2 witness must NOT authorize the earlier grant.
    EXPECT_TRUE(frontier.visible_engrams_at("default", "default", "2026-06-05T00:00:00Z").empty());
    // At T2, the engram becomes visible.
    EXPECT_TRUE(frontier.visible_engrams_at("default", "default", "2026-06-10T00:00:00Z")
                    .contains("eng-delayed"));
}

TEST(KnowledgeFrontierVisible, SubMillisecondAndOffsetTimestampOrdering) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    KnowledgeFrontier frontier(*adapter);

    // Group joined at .000400Z must NOT appear at .000100Z (julianday rounds both to same ms!).
    frontier.record_group_membership(
        "default", "alice", "eng-team", "2026-06-01T00:00:00.000400Z", conn);
    EXPECT_TRUE(frontier.group_members_at(
        "default", "eng-team", "2026-06-01T00:00:00.000100Z").empty());
    EXPECT_TRUE(frontier.group_members_at(
        "default", "eng-team", "2026-06-01T00:00:00.000400Z").contains("alice"));

    // Variable-width fractional (.5Z vs whole-second Z) and offset (+02:00) exact comparison:
    frontier.record_presence_from_statement(
        "default", {"alice"}, "eng-half-sec", "2026-06-01T02:00:00.5+02:00", conn);
    EXPECT_FALSE(frontier.visible_engrams_at(
        "default", "alice", "2026-06-01T00:00:00Z").contains("eng-half-sec"));
    EXPECT_TRUE(frontier.visible_engrams_at(
        "default", "alice", "2026-06-01T00:00:00.5Z").contains("eng-half-sec"));

    // Edge 9-digit nanosecond and year-9999 fractional timestamps must be accepted cleanly.
    frontier.record_presence_from_statement(
        "default", {"alice"}, "eng-nano", "2026-06-01T02:00:00.123456789Z", conn);
    EXPECT_FALSE(frontier.visible_engrams_at(
        "default", "alice", "2026-06-01T02:00:00.123456781Z").contains("eng-nano"));
    EXPECT_TRUE(frontier.visible_engrams_at(
        "default", "alice", "2026-06-01T02:00:00.123456789Z").contains("eng-nano"));
    EXPECT_TRUE(frontier.visible_engrams_at(
        "default", "alice", "9999-12-31T23:59:59.5Z").contains("eng-nano"));
}

TEST(KnowledgeFrontierVisible, GroupMembershipPreservesEmbeddedNulIdentity) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    KnowledgeFrontier frontier(*adapter);

    const std::string nul_id("alice\0evil", 10);
    sqlite3_stmt* raw = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_prepare_v2(
        conn.raw(),
        "INSERT INTO cognizer_group_membership(tenant_id,group_id,cognizer_id,joined_at,left_at,recorded_at) "
        "VALUES('default','team',?,'2026-06-01T00:00:00Z',NULL,'2026-06-01T00:00:00Z')",
        -1, &raw, nullptr));
    starling::persistence::StmtHandle h(raw);
    ASSERT_EQ(SQLITE_OK, sqlite3_bind_text(raw, 1, nul_id.data(), static_cast<int>(nul_id.size()), SQLITE_TRANSIENT));
    ASSERT_EQ(SQLITE_DONE, sqlite3_step(raw));

    const auto members = frontier.group_members_at("default", "team", "2026-06-02T00:00:00Z");
    EXPECT_TRUE(members.contains(nul_id));
    EXPECT_FALSE(members.contains("alice"));
}

TEST(KnowledgeFrontierVisible, LegacyStatementInferredPresenceCannotAuthorizeWitnessOrEarlierGrant) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    KnowledgeFrontier frontier(*adapter);

    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-leg-pres','default','user_provided','store','standard','public',"
        "'src-lp','facade','1','1',0,'[]',1,'hlp','keep','2026-06-01T00:00:00Z')");
    // Poisoned legacy/statement_inferred presence log entry must NOT count as independent witness!
    conn.exec(
        "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
        "('lp-bob','default','bob','eng-leg-pres','2026-06-01T00:00:00Z','default','statement_inferred'),"
        "('lp-carol','default','carol','eng-leg-pres','2026-06-01T00:00:00Z','default','legacy')");

    const auto w_bob = starling::cognizer::check_non_statement_witness(
        conn.raw(), "default", "bob", "eng-leg-pres");
    EXPECT_FALSE(w_bob.authorized);
    const auto w_carol = starling::cognizer::check_non_statement_witness(
        conn.raw(), "default", "carol", "eng-leg-pres");
    EXPECT_FALSE(w_carol.authorized);

    // Even if bob has a backdated explicit_told at T1=06-01 and an authoritative witness arrives only at T2=06-10,
    // visibility before T2 stays false and only unlocks at T2.
    conn.exec(
        "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,source_engram_id,"
        "fact_kind,asserted_at,metadata_json) VALUES"
        "('backdated-told','default','bob','s1','eng-leg-pres','explicit_told','2026-06-01T00:00:00Z','{}')");
    frontier.record_presence_from_statement(
        "default", {"bob"}, "eng-leg-pres", "2026-06-10T00:00:00Z", conn, "authoritative");

    EXPECT_FALSE(frontier.visible_engrams_at("default", "bob", "2026-06-05T00:00:00Z").contains("eng-leg-pres"));
    EXPECT_TRUE(frontier.visible_engrams_at("default", "bob", "2026-06-10T00:00:00Z").contains("eng-leg-pres"));
    EXPECT_FALSE(frontier.visible_engrams_at("default", "carol", "2026-06-15T00:00:00Z").contains("eng-leg-pres"));
}

TEST(KnowledgeFrontierVisible, SelfNamingNonAuthStmtLaterWitnessUndatedAndAuthMin) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    KnowledgeFrontier frontier(*adapter);

    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-self','default','user_provided','store','standard','public',"
        "'src-sn','facade','1','1',0,'[]',1,'hsn','keep','2026-06-01T00:00:00Z'),"
        "('eng-undated','default','user_provided','store','standard','public',"
        "'src-ud','facade','1','1',0,'[]',1,'hud','keep',''),"
        "('eng-min','default','user_provided','store','standard','public',"
        "'src-mn','facade','1','1',0,'[]',1,'hmn','keep','2026-06-01T00:00:00Z');"
        // T1=06-01 self-naming non-authoritative statement referencing eng-self for 'bob' and tenant-named 'default'.
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
        "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
        "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-self-bob','default','bob','first_person','cognizer','bob','likes','str','tea','hb','v1','believes','pos',0.9,"
        "'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[{\"engram_ref\":\"eng-self\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('s-self-def','default','default','first_person','cognizer','bob','likes','str','tea','hd','v1','believes','pos',0.9,"
        "'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[{\"engram_ref\":\"eng-self\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('s-auth-min','default','alice','first_person','cognizer','bob','likes','str','tea','hm','v1','believes','pos',0.9,"
        "'2026-06-03T00:00:00Z',0.5,'{}',0.0,'2026-06-03T00:00:00Z','user_input','[{\"engram_ref\":\"eng-min\"}]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-03T00:00:00Z','2026-06-03T00:00:00Z'),"
        "('s-undated','default','dave','first_person','cognizer','bob','likes','str','tea','hu','v1','believes','pos',0.9,"
        "'',0.5,'{}',0.0,'','user_input','[{\"engram_ref\":\"eng-undated\"}]','[\"dave\"]',1,'consolidated','approved',0,'','');"
        // Independent witness arrives ONLY at T2 = 2026-06-10.
        "INSERT INTO source_documents(tenant_id,holder_id,engram_ref,registered_at) VALUES"
        "('default','bob','eng-self','2026-06-10T00:00:00Z'),"
        "('default','default','eng-self','2026-06-10T00:00:00Z'),"
        "('default','dave','eng-undated',''),"
        "('default','bob','eng-min','2026-06-08T00:00:00Z');"
        // Legacy presence & accessible_source backdated to T1=06-01 for both bob and tenant-named 'default'.
        "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
        "('lp-s-bob','default','bob','eng-self','2026-06-01T00:00:00Z','default','legacy'),"
        "('lp-s-def','default','default','eng-self','2026-06-01T00:00:00Z','default','legacy');"
        "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,source_engram_id,fact_kind,asserted_at,metadata_json) VALUES"
        "('ff-s-bob','default','bob',NULL,'eng-self','accessible_source','2026-06-01T00:00:00Z','{}'),"
        "('ff-s-def','default','default',NULL,'eng-self','accessible_source','2026-06-01T00:00:00Z','{}'),"
        "('ff-ud-acc','default','dave',NULL,'eng-undated','accessible_source','2026-06-01T00:00:00Z','{}'),"
        "('ff-ud-told','default','dave','s-undated','eng-undated','explicit_told','2026-06-01T00:00:00Z','{}');");

    // Neither bob nor 'default' sees eng-self before T2=06-10, even with T1 non-authoritative statement + T1 legacy presence/accessible_source!
    for (const char* who : {"bob", "default"}) {
        EXPECT_FALSE(frontier.visible_engrams_at("default", who, "2026-06-05T00:00:00Z").contains("eng-self")) << who;
        EXPECT_TRUE(frontier.visible_engrams_at("default", who, "2026-06-10T00:00:00Z").contains("eng-self")) << who;
    }

    // Undated positive witness must fail historical as_of checks.
    EXPECT_FALSE(frontier.visible_engrams_at("default", "dave", "2026-06-15T00:00:00Z").contains("eng-undated"));

    // evaluate_explicit_told_grant returns min(non_statement=06-08, auth_stmt=06-03) = 06-03.
    const auto g = starling::cognizer::evaluate_explicit_told_grant(
        conn.raw(), "default", "bob", "s-auth-min", "eng-min");
    EXPECT_TRUE(g.authorized);
    ASSERT_TRUE(g.earliest_witness_ts.has_value());
    EXPECT_EQ(*g.earliest_witness_ts, "2026-06-03T00:00:00Z");
}

TEST(KnowledgeFrontierVisible, GroupPrefixedMembersRejectedAndColonIdentityNoCollision) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    KnowledgeFrontier frontier(*adapter);

    EXPECT_THROW(
        frontier.record_group_membership("default", "group:nested", "team", "2026-06-01T00:00:00Z", conn),
        std::invalid_argument);
    conn.exec(
        "INSERT INTO cognizer_group_membership(tenant_id,group_id,cognizer_id,joined_at,left_at,recorded_at) VALUES"
        "('default','team','group:poison','2026-06-01T00:00:00Z',NULL,'2026-06-01T00:00:00Z'),"
        "('default','team','alice','2026-06-01T00:00:00Z',NULL,'2026-06-01T00:00:00Z')");
    const auto members = frontier.group_members_at("default", "team", "2026-06-02T00:00:00Z");
    EXPECT_EQ(members.size(), 1u);
    EXPECT_TRUE(members.contains("alice"));
    EXPECT_FALSE(members.contains("group:poison"));

    // Colon-split ("a:b"+"c" vs "a"+"b:c") and cross-tenant rows must never overwrite each other.
    frontier.record_presence_from_statement("t1", {"a:b"}, "c", "2026-06-01T00:00:00Z", conn, "legacy");
    frontier.record_presence_from_statement("t1", {"a"}, "b:c", "2026-06-02T00:00:00Z", conn, "authoritative");
    frontier.record_presence_from_statement("t2", {"a:b"}, "c", "2026-06-03T00:00:00Z", conn, "authoritative");
    frontier.record_explicit_told("t1", {"a:b"}, "s1", "c", "2026-06-01T00:00:00Z", conn);
    frontier.record_explicit_told("t1", {"a"}, "s1", "b:c", "2026-06-02T00:00:00Z", conn);

    auto scalar_text = [&](const char* sql) {
        sqlite3_stmt* s = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(conn.raw(), sql, -1, &s, nullptr), SQLITE_OK);
        starling::persistence::StmtHandle h(s);
        std::string out;
        if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_text(s, 0) != nullptr) {
            out = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        }
        return out;
    };
    EXPECT_EQ(scalar_text("SELECT witness_provenance || '@' || observed_at FROM cognizer_presence_log "
                          "WHERE tenant_id='t1' AND cognizer_id='a:b' AND engram_id='c'"),
              "legacy@2026-06-01T00:00:00Z");
    EXPECT_EQ(scalar_text("SELECT witness_provenance || '@' || observed_at FROM cognizer_presence_log "
                          "WHERE tenant_id='t1' AND cognizer_id='a' AND engram_id='b:c'"),
              "authoritative@2026-06-02T00:00:00Z");
    EXPECT_EQ(scalar_text("SELECT witness_provenance || '@' || observed_at FROM cognizer_presence_log "
                          "WHERE tenant_id='t2' AND cognizer_id='a:b' AND engram_id='c'"),
              "authoritative@2026-06-03T00:00:00Z");
    EXPECT_EQ(scalar_text("SELECT CAST(COUNT(*) AS TEXT) FROM cognizer_frontier_facts"), "2");

    // P3 #1: Pre-existing legacy-ID explicit_told row updates asserted_at in place without inserting duplicates.
    conn.exec(
        "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,"
        "source_engram_id,fact_kind,asserted_at,metadata_json) VALUES"
        "('legacy-uuid-fact','default','bob','s-leg-1','eng-leg-1','explicit_told','2026-06-01T00:00:00Z','{}')");
    frontier.record_explicit_told("default", {"bob"}, "s-leg-1", "eng-leg-1", "2026-06-05T00:00:00Z", conn);
    frontier.record_explicit_told("default", {"bob"}, "s-leg-1", "eng-leg-1", "2026-06-10T00:00:00Z", conn);
    EXPECT_EQ(scalar_text("SELECT CAST(COUNT(*) AS TEXT) FROM cognizer_frontier_facts "
                          "WHERE tenant_id='default' AND cognizer_id='bob' "
                          "  AND fact_kind='explicit_told' AND statement_id='s-leg-1'"),
              "1");
    EXPECT_EQ(scalar_text("SELECT asserted_at FROM cognizer_frontier_facts WHERE id='legacy-uuid-fact'"),
              "2026-06-01T00:00:00Z");
}

TEST(KnowledgeFrontierVisible, RepeatingEarlierToldOrAccessiblePreservesJune1Visibility) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    KnowledgeFrontier frontier(*adapter);

    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-p210-told','default','user_provided','store','standard','public',"
        "'src-t','facade','1','1',0,'[]',1,'ht','keep','2026-06-01T00:00:00Z'),"
        "('eng-p210-acc','default','user_provided','store','standard','public',"
        "'src-a','facade','1','1',0,'[]',1,'ha','keep','2026-06-01T00:00:00Z'),"
        "('eng-p210-leg','default','user_provided','store','standard','public',"
        "'src-l','facade','1','1',0,'[]',1,'hl','keep','2026-06-01T00:00:00Z');"
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
        "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
        "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-p210','default','alice','first_person','cognizer','bob','likes','str','tea','hp210','v1','believes','pos',0.9,"
        "'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[{\"engram_ref\":\"eng-p210-told\"}]',"
        "'[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO source_documents(tenant_id,holder_id,engram_ref,registered_at) VALUES"
        "('default','bob','eng-p210-acc','2026-06-01T00:00:00Z'),"
        "('default','bob','eng-p210-leg','2026-06-01T00:00:00Z');"
        "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,source_engram_id,"
        "fact_kind,asserted_at,metadata_json) VALUES"
        "('legacy-acc-id','default','bob',NULL,'eng-p210-leg','accessible_source','2026-06-01T00:00:00Z','{}');");

    frontier.record_explicit_told("default", {"bob"}, "s-p210", "eng-p210-told", "2026-06-01T00:00:00Z", conn);
    frontier.record_accessible_source("default", "bob", "slack", "eng-p210-acc", "2026-06-01T00:00:00Z", conn);

    auto v_before = frontier.visible_engrams_at("default", "bob", "2026-06-03T00:00:00Z");
    EXPECT_TRUE(v_before.contains("eng-p210-told"));
    EXPECT_TRUE(v_before.contains("eng-p210-acc"));
    EXPECT_TRUE(v_before.contains("eng-p210-leg"));

    // Repeat both explicit_told and accessible_source on June 5: June 1 visibility must NOT regress!
    frontier.record_explicit_told("default", {"bob"}, "s-p210", "eng-p210-told", "2026-06-05T00:00:00Z", conn);
    frontier.record_accessible_source("default", "bob", "slack", "eng-p210-acc", "2026-06-05T00:00:00Z", conn);
    frontier.record_accessible_source("default", "bob", "slack", "eng-p210-leg", "2026-06-05T00:00:00Z", conn);

    auto v_after = frontier.visible_engrams_at("default", "bob", "2026-06-03T00:00:00Z");
    EXPECT_TRUE(v_after.contains("eng-p210-told"));
    EXPECT_TRUE(v_after.contains("eng-p210-acc"));
    EXPECT_TRUE(v_after.contains("eng-p210-leg"));
}
