#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/sqlite_handles.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>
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
