#include <gtest/gtest.h>
#include <sqlite3.h>
#include <nlohmann/json.hpp>
#include <string>
#include "starling/extractor/claim_contract.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/retrieval/source_retriever.hpp"

namespace {

void open_memory(sqlite3*& db) {
    db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
}

int count_rows(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    const int n = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return n;
}

}  // namespace

TEST(MigrationRunner, AppliesEveryMigrationOnce) {
    sqlite3* db;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner r(db);
    r.migrate_to_latest();
    const auto applied = r.applied();
    EXPECT_FALSE(applied.empty());
    EXPECT_EQ(applied.front().version, 1);
    sqlite3_close(db);
}

TEST(MigrationRunner, IdempotentSecondRun) {
    sqlite3* db;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner r(db);
    r.migrate_to_latest();
    const auto first = r.applied().size();
    r.migrate_to_latest();
    EXPECT_EQ(r.applied().size(), first);
    sqlite3_close(db);
}

TEST(MigrationRunner, P1MandatoryIndexExists) {
    sqlite3* db;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner(db).migrate_to_latest();
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM sqlite_master "
        "WHERE type='index' AND name='idx_statement_id_tenant'"), 1);
    sqlite3_close(db);
}

TEST(MigrationRunner, DetectsChecksumDrift) {
    sqlite3* db;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner(db).migrate_to_latest();
    // Tamper: rewrite the recorded checksum so the next migrate sees drift.
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(db,
        "UPDATE schema_migrations SET checksum='deadbeef' WHERE version=1",
        nullptr, nullptr, &err), SQLITE_OK);
    EXPECT_THROW(
        starling::persistence::MigrationRunner(db).migrate_to_latest(),
        starling::persistence::MigrationDriftError);
    sqlite3_close(db);
}

TEST(MigrationRunner, QuarantinesOrAdvancesLegacyTenantNamedGrantsToEarliestWitness) {
    sqlite3* db = nullptr;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner(db).migrate_to_latest();

    auto exec_ok = [&](const char* sql) {
        char* err = nullptr;
        ASSERT_EQ(sqlite3_exec(db, sql, nullptr, nullptr, &err), SQLITE_OK)
            << (err ? err : "");
    };
    exec_ok(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-delayed','default','user_provided','store','standard','public','s1','facade','1','1',0,'[]',1,'h1','keep','2026-06-01T00:00:00Z'),"
        "('eng-priv','default','user_provided','store','standard','public','s2','facade','1','1',0,'[]',1,'h2','keep','2026-06-01T00:00:00Z')");
    exec_ok(
        "INSERT INTO source_documents(tenant_id,holder_id,engram_ref,registered_at) VALUES"
        "('default','alice','eng-delayed','2026-06-01T00:00:00Z'),"
        "('default','alice','eng-priv','2026-06-01T00:00:00Z')");
    exec_ok(
        "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel) VALUES"
        "('def:eng-delayed','default','default','eng-delayed','2026-06-10T00:00:00Z','default')");
    exec_ok(
        "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,source_engram_id,"
        "fact_kind,asserted_at,metadata_json) VALUES"
        "('g-delayed','default','default',NULL,'eng-delayed','accessible_source','2026-06-01T00:00:00Z','{}'),"
        "('g-priv','default','default',NULL,'eng-priv','accessible_source','2026-06-01T00:00:00Z','{}')");

    starling::persistence::MigrationRunner(db).migrate_to_latest();

    auto text_one = [&](const char* sql) {
        sqlite3_stmt* s = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &s, nullptr), SQLITE_OK);
        std::string out;
        if (sqlite3_step(s) == SQLITE_ROW) {
            const auto* p = sqlite3_column_text(s, 0);
            if (p != nullptr) out = reinterpret_cast<const char*>(p);
        }
        sqlite3_finalize(s);
        return out;
    };
    EXPECT_EQ(text_one("SELECT asserted_at FROM cognizer_frontier_facts WHERE id='g-delayed'"),
              "2026-06-10T00:00:00Z");
    EXPECT_EQ(count_rows(db, "SELECT COUNT(*) FROM cognizer_frontier_facts WHERE id='g-priv'"), 0);
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM cognizer_frontier_facts "
        "WHERE cognizer_id='__system_tenant__:default' AND source_engram_id='eng-priv'"), 1);
    sqlite3_close(db);
}

TEST(MigrationRunner, BackfillsMultiClauseLegacyV3TimezoneLessObservedAtAndMarksCompletion) {
    sqlite3* db = nullptr;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner(db).migrate_to_latest();

    const std::string payload =
        "@starling/source-turn-v3 {\"speaker\":\"alice\",\"text\":\"turn zero\","
        "\"audience\":[\"alice\",\"bob\"],\"session_id\":\"s-legacy\",\"turn_index\":0,"
        "\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-05-20T14:30:00\"}\n"
        "@starling/source-turn-v3 {\"speaker\":\"bob\",\"text\":\"turn one\","
        "\"audience\":[\"alice\",\"bob\"],\"session_id\":\"s-legacy\",\"turn_index\":1,"
        "\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-05-20T14:31:00\"}";

    {
        sqlite3_stmt* raw = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
            db,
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
            "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
            "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
            "VALUES('eng-leg-v3','default','user_provided','store','standard','internal','leg-1','facade','1','1',0,'[]',1,'h-leg','audit_retain',?1,'2026-05-20T14:35:00Z')",
            -1, &raw, nullptr), SQLITE_OK);
        sqlite3_bind_blob(raw, 1, payload.data(), static_cast<int>(payload.size()), SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(raw), SQLITE_DONE);
        sqlite3_finalize(raw);
    }
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(
        db,
        "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
        "audience_json,turn_index,observed_at,provenance,content_id) VALUES"
        "('default','eng-leg-v3','c0','alice','s-legacy','[\"alice\",\"bob\"]',0,'2026-05-20T14:30:00','source_time',''),"
        "('default','eng-leg-v3','c1','bob','s-legacy','[\"alice\",\"bob\"]',1,'2026-05-20T14:31:00','source_time','');"
        "DELETE FROM migration_data_state WHERE name='backfill_source_content_ids_v1';",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");

    starling::persistence::MigrationRunner(db).migrate_to_latest();

    auto cid_of = [&](const char* clause) {
        sqlite3_stmt* s = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(
            db, "SELECT COALESCE(content_id,'') FROM source_unit_meta WHERE engram_ref='eng-leg-v3' AND clause_id=?1",
            -1, &s, nullptr), SQLITE_OK);
        sqlite3_bind_text(s, 1, clause, -1, SQLITE_STATIC);
        EXPECT_EQ(sqlite3_step(s), SQLITE_ROW);
        std::string out(reinterpret_cast<const char*>(sqlite3_column_text(s, 0)));
        sqlite3_finalize(s);
        return out;
    };
    const std::string exp0 = starling::retrieval::legacy_raw_source_unit_content_id(
        "s-legacy", 0, "alice", "turn zero", {"alice", "bob"}, "2026-05-20T14:30:00", "source_time");
    const std::string exp1 = starling::retrieval::legacy_raw_source_unit_content_id(
        "s-legacy", 1, "bob", "turn one", {"alice", "bob"}, "2026-05-20T14:31:00", "source_time");
    EXPECT_EQ(cid_of("c0"), exp0);
    EXPECT_EQ(cid_of("c1"), exp1);
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM migration_data_state WHERE name='backfill_source_content_ids_v1'"), 1);
    sqlite3_close(db);
}

TEST(MigrationRunner, ReconcilesOrdinaryHolderBackdatedGrantsLegacyPresenceAndSubsecondPositions) {
    sqlite3* db = nullptr;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner(db).migrate_to_latest();

    auto exec_ok = [&](const char* sql) {
        char* err = nullptr;
        ASSERT_EQ(sqlite3_exec(db, sql, nullptr, nullptr, &err), SQLITE_OK)
            << (err ? err : "");
    };
    exec_ok(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-ord','default','user_provided','store','standard','public','so1','facade','1','1',0,'[]',1,'ho1','keep','2026-06-01T00:00:00Z'),"
        "('eng-unauth','default','user_provided','store','standard','public','so2','facade','1','1',0,'[]',1,'ho2','keep','2026-06-01T00:00:00Z')");
    // Ordinary holder 'bob' has an uncorroborated legacy presence row (statement_inferred) at T1 and
    // an authoritative source_documents witness only at T2 = 2026-06-12.
    exec_ok(
        "INSERT INTO source_documents(tenant_id,holder_id,engram_ref,registered_at) VALUES"
        "('default','alice','eng-ord','2026-06-01T00:00:00Z'),"
        "('default','bob','eng-ord','2026-06-12T00:00:00Z'),"
        "('default','alice','eng-unauth','2026-06-01T00:00:00Z')");
    exec_ok(
        "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
        "('p-legacy-bob','default','bob','eng-unauth','2026-06-01T00:00:00Z','default','statement_inferred')");
    exec_ok(
        "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,source_engram_id,"
        "fact_kind,asserted_at,metadata_json) VALUES"
        "('g-bob-early','default','bob',NULL,'eng-ord','accessible_source','2026-06-01T00:00:00Z','{}'),"
        "('g-bob-unauth','default','bob','s-unauth','eng-unauth','explicit_told','2026-06-01T00:00:00Z','{}')");
    // P2 #14: Subsecond inverted perception_state positions: .5Z currently has lower position than Z!
    exec_ok(
        "INSERT INTO perception_state(tenant_id,cognizer_id,theme_id,state_dim,state_value,"
        "observed_at,position,source_event_id) VALUES"
        "('default','alice','ball','location','box','2026-06-01T00:00:00.5Z',1,'e-half'),"
        "('default','alice','ball','location','basket','2026-06-01T00:00:00Z',2,'e-whole')");

    starling::persistence::MigrationRunner(db).migrate_to_latest();

    auto text_one = [&](const char* sql) {
        sqlite3_stmt* s = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &s, nullptr), SQLITE_OK);
        std::string out;
        if (sqlite3_step(s) == SQLITE_ROW) {
            const auto* p = sqlite3_column_text(s, 0);
            if (p != nullptr) out = reinterpret_cast<const char*>(p);
        }
        sqlite3_finalize(s);
        return out;
    };
    auto int_one = [&](const char* sql) {
        sqlite3_stmt* s = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &s, nullptr), SQLITE_OK);
        int v = -1;
        if (sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int(s, 0);
        sqlite3_finalize(s);
        return v;
    };

    // P1 #1 + #3: ordinary holder 'bob' grant clamped to T2=06-12; uncorroborated grant & legacy presence removed.
    EXPECT_EQ(text_one("SELECT asserted_at FROM cognizer_frontier_facts WHERE id='g-bob-early'"),
              "2026-06-12T00:00:00Z");
    EXPECT_EQ(count_rows(db, "SELECT COUNT(*) FROM cognizer_frontier_facts WHERE id='g-bob-unauth'"), 0);
    EXPECT_EQ(count_rows(db, "SELECT COUNT(*) FROM cognizer_presence_log WHERE id='p-legacy-bob'"), 0);
    // P2 #14: .5Z ordered AFTER whole-second Z.
    EXPECT_LT(int_one("SELECT position FROM perception_state WHERE source_event_id='e-whole'"),
              int_one("SELECT position FROM perception_state WHERE source_event_id='e-half'"));
    sqlite3_close(db);
}

TEST(MigrationRunner, UnresolvedBackfillRecordedAndBlocksCompletionUntilRepaired) {
    sqlite3* db = nullptr;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner(db).migrate_to_latest();

    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(
        db,
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
        "VALUES('eng-bad-bf','default','user_provided','store','standard','internal','bad-bf','facade','1','1',0,'[]',1,'hbf','audit_retain',X'7b6e6f74','2026-05-20T14:35:00Z');"
        "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
        "audience_json,turn_index,observed_at,provenance,content_id) "
        "VALUES('default','eng-bad-bf','c0','alice','s-bf','[\"alice\"]',0,'2026-05-20T14:30:00Z','source_time','');"
        "DELETE FROM migration_data_state WHERE name='backfill_source_content_ids_v1';",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");

    // Wait: plain text "not" or invalid UTF-8 / truncated v3 forces failure: let's inject a valid v3 prefix with corrupt JSON!
    ASSERT_EQ(sqlite3_exec(
        db,
        "UPDATE engrams SET payload_inline=CAST('@starling/source-turn-v3 {corrupt' AS BLOB) "
        "WHERE id='eng-bad-bf'",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");

    starling::persistence::MigrationRunner(db).migrate_to_latest();
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM source_unit_backfill_unresolved WHERE engram_ref='eng-bad-bf' AND clause_id='c0'"), 1);
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM migration_data_state WHERE name='backfill_source_content_ids_v1'"), 0);

    // Repair payload_inline -> re-running clears unresolved table and marks completion.
    const std::string good_payload =
        "@starling/source-turn-v3 {\"speaker\":\"alice\",\"text\":\"repaired turn\","
        "\"audience\":[\"alice\"],\"session_id\":\"s-bf\",\"turn_index\":0,"
        "\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-05-20T14:30:00Z\"}";
    {
        sqlite3_stmt* s = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "UPDATE engrams SET payload_inline=?1 WHERE id='eng-bad-bf'",
                                     -1, &s, nullptr), SQLITE_OK);
        sqlite3_bind_blob(s, 1, good_payload.data(), static_cast<int>(good_payload.size()), SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(s), SQLITE_DONE);
        sqlite3_finalize(s);
    }
    starling::persistence::MigrationRunner(db).migrate_to_latest();
    EXPECT_EQ(count_rows(db, "SELECT COUNT(*) FROM source_unit_backfill_unresolved"), 0);
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM migration_data_state WHERE name='backfill_source_content_ids_v1'"), 1);
    sqlite3_close(db);
}
