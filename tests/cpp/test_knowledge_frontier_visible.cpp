#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

#include <gtest/gtest.h>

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
    frontier.record_presence_from_statement("default", {"alice"}, "eng", "2026", adapter->connection());
    sqlite3_progress_handler(adapter->connection().raw(), 1, [](void*) { return 1; }, nullptr);
    EXPECT_THROW((void)frontier.visible_engrams_at("default", "alice", "2099"),
                 starling::persistence::SqliteError);
    sqlite3_progress_handler(adapter->connection().raw(), 0, nullptr, nullptr);
}
TEST(KnowledgeFrontierVisible, OversizedBindIsNotSilentlyIgnored) {
    auto adapter = SqliteAdapter::open(":memory:");
    KnowledgeFrontier frontier(*adapter);
    sqlite3_limit(adapter->connection().raw(), SQLITE_LIMIT_LENGTH, 1000);
    EXPECT_THROW((void)frontier.visible_engrams_at(std::string(1001, 'x'), "alice", "2099"),
                 starling::persistence::SqliteError);
}

