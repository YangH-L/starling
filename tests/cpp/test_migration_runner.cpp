#include <gtest/gtest.h>
#include <sqlite3.h>
#include <unistd.h>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/cognizer/perception_reconstructor.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/retrieval/source_retriever.hpp"
#include "starling/store/episodic_event_store.hpp"
#include "starling/tom/mentalizing.hpp"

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

TEST(MigrationRunner, LegacySelfNamingAdvancesFrozenPre0042MatchesV42AndBackfillPrunesRepaired) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-r4-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);
    const fs::path db_path = tmp_dir / "legacy.db";

    {
        auto rw = starling::persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();
        conn.exec(
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
            "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
            "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
            "('eng-adv','default','user_provided','store','standard','public','sa','facade','1','1',0,'[]',1,'ha','keep','2026-06-01T00:00:00Z'),"
            "('eng-inferred','default','user_provided','store','standard','public','si','facade','1','1',0,'[]',1,'hi','keep','2026-06-01T00:00:00Z'),"
            "('eng-physical','default','user_provided','store','standard','public','sp','facade','1','1',0,'[]',1,'hp','keep','2026-06-01T00:00:00Z');"
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
            "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
            "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
            "('s-adv-bob','default','bob','first_person','cognizer','bob','likes','str','tea','hb','v1','believes','pos',0.9,"
            "'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[{\"engram_ref\":\"eng-adv\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-adv-def','default','default','first_person','cognizer','default','likes','str','tea','hd','v1','believes','pos',0.9,"
            "'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[{\"engram_ref\":\"eng-adv\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-inf','default','alice','first_person','cognizer','alice','likes','str','jazz','hz','v1','believes','pos',0.9,"
            "'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[{\"engram_ref\":\"eng-inferred\"}]','[\"alice\",\"bob\"]',0,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-phys','default','alice','first_person','cognizer','alice','put','entity','ball','hb2','v1','occurred','pos',0.9,"
            "'2026-06-02T00:00:00Z',0.5,'{}',0.0,'2026-06-02T00:00:00Z','user_input','[{\"engram_ref\":\"eng-physical\"}]','[\"alice\",\"bob\"]',0,'consolidated','approved',0,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z');"
            "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
            "('s-phys','default',1,'room','[\"alice\",\"bob\"]','put');"
            "INSERT INTO source_documents(tenant_id,holder_id,engram_ref,registered_at) VALUES"
            "('default','bob','eng-adv','2026-06-10T00:00:00Z'),"
            "('default','default','eng-adv','2026-06-10T00:00:00Z');"
            "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
            "('p-adv-bob','default','bob','eng-adv','2026-06-01T00:00:00Z','default','legacy'),"
            "('p-adv-def','default','default','eng-adv','2026-06-01T00:00:00Z','default','legacy'),"
            "('p-inf-bob','default','bob','eng-inferred','2026-06-01T00:00:00Z','default','legacy'),"
            "('p-phys-bob','default','bob','eng-physical','2026-06-02T00:00:00Z','default','legacy');"
            "INSERT INTO cognizer_frontier_facts(id,tenant_id,cognizer_id,statement_id,source_engram_id,fact_kind,asserted_at,metadata_json) VALUES"
            "('f-adv-bob','default','bob',NULL,'eng-adv','accessible_source','2026-06-01T00:00:00Z','{}'),"
            "('f-adv-def','default','default',NULL,'eng-adv','accessible_source','2026-06-01T00:00:00Z','{}');"
            // Strip schema back to 0041 (pre-0042).
            "DROP TABLE IF EXISTS holder_read_cutoffs;"
            "DROP TABLE IF EXISTS commitment_transitions;"
            "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
            "DROP TABLE IF EXISTS zvec_vectors;"
            "ALTER TABLE shared_source_events DROP COLUMN resolved_audience_json;"
            "ALTER TABLE shared_source_events DROP COLUMN receipt_version;"
            "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
            "ALTER TABLE statements DROP COLUMN audience_authoritative;"
            "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
            "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
            "DELETE FROM schema_migrations WHERE version >= 42;");
        rw->close();
    }

    // Frozen pre-0042 visibility: eng-physical visible, eng-inferred hidden, eng-adv hidden before 06-10 & visible at 06-10!
    std::unordered_set<std::string> frozen_early;
    std::unordered_set<std::string> frozen_late;
    {
        auto ro = starling::persistence::SqliteAdapter::open_read_only(
            db_path, starling::persistence::ReadOnlyFreeze::Frozen);
        starling::cognizer::KnowledgeFrontier frontier(*ro);
        frozen_early = frontier.visible_engrams_at("default", "bob", "2026-06-05T00:00:00Z");
        frozen_late = frontier.visible_engrams_at("default", "bob", "2026-06-10T00:00:00Z");
        EXPECT_TRUE(frozen_early.contains("eng-physical"));
        EXPECT_FALSE(frozen_early.contains("eng-inferred"));
        EXPECT_FALSE(frozen_early.contains("eng-adv"));
        EXPECT_TRUE(frozen_late.contains("eng-adv"));
        ro->close();
    }

    // Migrate to latest -> exact parity + physical row promoted to 'authoritative' + T1->T2 advanced!
    {
        auto rw = starling::persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();
        starling::cognizer::KnowledgeFrontier frontier(*rw);
        EXPECT_EQ(frontier.visible_engrams_at("default", "bob", "2026-06-05T00:00:00Z"), frozen_early);
        EXPECT_EQ(frontier.visible_engrams_at("default", "bob", "2026-06-10T00:00:00Z"), frozen_late);
        EXPECT_FALSE(frontier.visible_engrams_at("default", "default", "2026-06-05T00:00:00Z").contains("eng-adv"));
        EXPECT_TRUE(frontier.visible_engrams_at("default", "default", "2026-06-10T00:00:00Z").contains("eng-adv"));

        auto text_cell = [&](const char* sql) {
            sqlite3_stmt* s = nullptr;
            EXPECT_EQ(sqlite3_prepare_v2(conn.raw(), sql, -1, &s, nullptr), SQLITE_OK);
            std::string v;
            if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_text(s, 0) != nullptr) {
                v = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
            }
            sqlite3_finalize(s);
            return v;
        };
        EXPECT_EQ(text_cell("SELECT observed_at FROM cognizer_presence_log WHERE id='p-adv-bob'"), "2026-06-10T00:00:00Z");
        EXPECT_EQ(text_cell("SELECT observed_at FROM cognizer_presence_log WHERE id='p-adv-def'"), "2026-06-10T00:00:00Z");
        EXPECT_EQ(text_cell("SELECT asserted_at FROM cognizer_frontier_facts WHERE id='f-adv-bob'"), "2026-06-10T00:00:00Z");
        EXPECT_EQ(text_cell("SELECT asserted_at FROM cognizer_frontier_facts WHERE id='f-adv-def'"), "2026-06-10T00:00:00Z");
        EXPECT_EQ(text_cell("SELECT witness_provenance FROM cognizer_presence_log WHERE id='p-phys-bob'"), "authoritative");
        EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log WHERE id='p-inf-bob'"), 0);
        rw->close();
    }
    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, PrunesDirectlyRepairedUnresolvedAndTracksEqualInstantSeqSentinel) {
    sqlite3* db = nullptr;
    ASSERT_NO_FATAL_FAILURE(open_memory(db));
    starling::persistence::MigrationRunner(db).migrate_to_latest();

    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(
        db,
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) VALUES"
        "('eng-u1','default','user_provided','store','standard','internal','u1','facade','1','1',0,'[]',1,'hu1','audit_retain',CAST('@starling/source-turn-v3 {bad' AS BLOB),'2026-05-20T14:35:00Z'),"
        "('eng-u2','default','user_provided','store','standard','internal','u2','facade','1','1',0,'[]',1,'hu2','audit_retain',CAST('@starling/source-turn-v3 {bad' AS BLOB),'2026-05-20T14:36:00Z');"
        "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
        "audience_json,turn_index,observed_at,provenance,content_id) VALUES"
        "('default','eng-u1','c0','alice','su','[\"alice\"]',0,'2026-05-20T14:30:00Z','source_time',''),"
        "('default','eng-u2','c0','alice','su','[\"alice\"]',0,'2026-05-20T14:31:00Z','source_time','');"
        "DELETE FROM migration_data_state WHERE name='backfill_source_content_ids_v1';",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");

    starling::persistence::MigrationRunner(db).migrate_to_latest();
    EXPECT_EQ(count_rows(db, "SELECT COUNT(*) FROM source_unit_backfill_unresolved"), 2);
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM migration_data_state WHERE name='backfill_source_content_ids_v1'"), 0);

    // Directly repair eng-u1's content_id without fixing eng-u2:
    // eng-u1 must be pruned from unresolved, eng-u2 kept, and completion sentinel still withheld!
    ASSERT_EQ(sqlite3_exec(
        db,
        "UPDATE source_unit_meta SET content_id='aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' "
        "WHERE engram_ref='eng-u1' AND clause_id='c0'",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    starling::persistence::MigrationRunner(db).migrate_to_latest();
    EXPECT_EQ(count_rows(db, "SELECT COUNT(*) FROM source_unit_backfill_unresolved"), 1);
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM source_unit_backfill_unresolved WHERE engram_ref='eng-u2'"), 1);
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM migration_data_state WHERE name='backfill_source_content_ids_v1'"), 0);

    // Also verify P2 #14 equal-instant seq tie-break + P2 #15 sentinel on perception_state.
    ASSERT_EQ(sqlite3_exec(
        db,
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
        "affect_json,activation,last_accessed,provenance,evidence_json,consolidation_state,review_status,"
        "nesting_depth,created_at,updated_at) VALUES"
        "('eq-s2','default','alice','first_person','cognizer','alice','move','entity','box','h2','v1','occurred','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('eq-s1','default','alice','first_person','cognizer','alice','put','entity','basket','h1','v1','occurred','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
        "('eq-s2','default',20,'room','[\"alice\"]','move'),"
        "('eq-s1','default',10,'room','[\"alice\"]','put');"
        "INSERT INTO perception_state(tenant_id,cognizer_id,theme_id,state_dim,state_value,observed_at,position,source_event_id) VALUES"
        "('default','alice','ball','location','box','2026-06-01T00:00:00Z',1,'eq-s2'),"
        "('default','alice','ball','location','basket','2026-06-01T00:00:00Z',2,'eq-s1');",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");

    starling::persistence::MigrationRunner(db).migrate_to_latest();
    auto int_one = [&](const char* sql) {
        sqlite3_stmt* s = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &s, nullptr), SQLITE_OK);
        int v = -1;
        if (sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int(s, 0);
        sqlite3_finalize(s);
        return v;
    };
    EXPECT_LT(int_one("SELECT position FROM perception_state WHERE source_event_id='eq-s1'"),
              int_one("SELECT position FROM perception_state WHERE source_event_id='eq-s2'"));
    EXPECT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM migration_data_state WHERE name='reconcile_perception_positions_v2'"), 1);

    // P2 #11: Swapping equal-sum positions (1 <-> 2) while signature is already recorded
    // must be detected on re-run and repaired cleanly.
    ASSERT_EQ(sqlite3_exec(
        db,
        "UPDATE perception_state SET position = CASE source_event_id WHEN 'eq-s1' THEN 2 WHEN 'eq-s2' THEN 1 ELSE position END;",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    EXPECT_GT(int_one("SELECT position FROM perception_state WHERE source_event_id='eq-s1'"),
              int_one("SELECT position FROM perception_state WHERE source_event_id='eq-s2'"));
    starling::persistence::MigrationRunner(db).migrate_to_latest();
    EXPECT_LT(int_one("SELECT position FROM perception_state WHERE source_event_id='eq-s1'"),
              int_one("SELECT position FROM perception_state WHERE source_event_id='eq-s2'"));

    // P2 #15: If BEFORE DELETE RAISE(IGNORE) blocks clearing backfill_source_content_ids_v1, fail loudly & rollback.
    ASSERT_EQ(sqlite3_exec(
        db,
        "UPDATE source_unit_meta SET content_id='aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' "
        "WHERE engram_ref='eng-u2' AND clause_id='c0';",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    starling::persistence::MigrationRunner(db).migrate_to_latest();
    ASSERT_EQ(count_rows(db,
        "SELECT COUNT(*) FROM migration_data_state WHERE name='backfill_source_content_ids_v1'"), 1);

    ASSERT_EQ(sqlite3_exec(
        db,
        "CREATE TRIGGER block_del_mds BEFORE DELETE ON migration_data_state BEGIN SELECT RAISE(IGNORE); END;"
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) VALUES"
        "('eng-blk','default','user_provided','store','standard','internal','blk','facade','1','1',0,'[]',1,'hblk','audit_retain',CAST('@starling/source-turn-v3 {bad' AS BLOB),'2026-05-20T14:40:00Z');"
        "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
        "audience_json,turn_index,observed_at,provenance,content_id) VALUES"
        "('default','eng-blk','c0','alice','sblk','[\"alice\"]',0,'2026-05-20T14:40:00Z','source_time','');",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    EXPECT_THROW(starling::persistence::MigrationRunner(db).migrate_to_latest(), std::runtime_error);
    EXPECT_EQ(count_rows(db, "SELECT COUNT(*) FROM source_unit_backfill_unresolved WHERE engram_ref='eng-blk'"), 0);
    sqlite3_close(db);
}

TEST(MigrationRunner, PhysicalV42WithOriginalChecksumMigratesWithoutDriftAndPreservesBystander) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-v42-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);
    const fs::path db_path = tmp_dir / "v42.db";

    // P1 #1: Physical v42 DB stamped with original 9c701693 checksum 6b035b09... must upgrade cleanly to latest!
    {
        auto rw = starling::persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();

        // Confirm embedded migration 42 literally keeps 9c701693 checksum 6b035b09...
        bool saw_42 = false;
        for (const auto& m : starling::persistence::MigrationRunner(conn.raw()).applied()) {
            if (m.version == 42) {
                saw_42 = true;
                EXPECT_EQ(m.checksum,
                          "6b035b09c195c03964ffb89f0916ed5ea6628ea816835a575b34bd1e7813bdc4");
            }
        }
        EXPECT_TRUE(saw_42);

        conn.exec(
            "DELETE FROM schema_migrations WHERE version >= 43;"
            "UPDATE schema_migrations "
            "   SET checksum='6b035b09c195c03964ffb89f0916ed5ea6628ea816835a575b34bd1e7813bdc4' "
            " WHERE version=42;"
            "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
            "ALTER TABLE zvec_vectors DROP COLUMN deleted;"
            "CREATE TABLE grounding_acts_old ("
            "    id TEXT PRIMARY KEY, "
            "    tenant_id TEXT NOT NULL, "
            "    common_ground_id TEXT NOT NULL, "
            "    act TEXT NOT NULL CHECK (act IN "
            "        ('assert','acknowledge','repair','withdraw','supersede',"
            "         'expire','unground')), "
            "    actor_cognizer_id TEXT, "
            "    statement_id TEXT, "
            "    occurred_at TEXT NOT NULL, "
            "    metadata_json TEXT NOT NULL DEFAULT '{}'"
            ");"
            "DROP TABLE grounding_acts;"
            "ALTER TABLE grounding_acts_old RENAME TO grounding_acts;"
            "CREATE INDEX idx_grounding_acts_cg "
            "    ON grounding_acts(tenant_id, common_ground_id, occurred_at);");
        rw->close();
    }

    {
        auto rw = starling::persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();
        EXPECT_EQ(rw->schema_version(), starling::persistence::MigrationRunner::latest_embedded_version());
        conn.exec(
            "INSERT INTO shared_source_events(tenant_id,event_key,payload_sha256,engram_refs_json,"
            "unit_content_ids_json,documents,turns,audience_rows,seq,created_at,"
            "resolved_audience_json,receipt_version,request_sha256) "
            "VALUES('default','k43','sha','[]','[]',1,1,1,1,'2026-06-01T00:00:00Z','[]',3,'req-v1:abc');"
            "INSERT INTO zvec_vectors(tenant_id,stmt_id,vector_blob,deleted) VALUES('default','s1',X'00',1);"
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) "
            "VALUES('ga-to','default','cg1','s1','timeout','system','2026-06-02T00:00:00Z');");
        rw->close();
    }
    fs::remove_all(tmp_dir);

    // P2 #7: Physical bystander only present in perception_state (not subject_id / participants_json)
    // stays visible in frozen pre-0042 AND is promoted to 'authoritative' on upgrade.
    const fs::path by_dir = tmp_dir / "bystander";
    fs::create_directories(by_dir);
    const fs::path by_db = by_dir / "by.db";
    {
        auto rw = starling::persistence::SqliteAdapter::open(by_db);
        rw->connection().exec(
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
            "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
            "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
            "('eng-by','default','user_provided','store','standard','public','sb','facade','1','1',0,'[]',1,'hb','keep','2026-06-01T00:00:00Z');"
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
            "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
            "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
            "('s-by','default','alice','first_person','cognizer','alice','put','entity','key','hk','v1','occurred','pos',0.9,"
            "'2026-06-02T00:00:00Z',0.5,'{}',0.0,'2026-06-02T00:00:00Z','user_input','[{\"engram_ref\":\"eng-by\"}]','[\"alice\"]',0,'consolidated','approved',0,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z');"
            "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
            "('s-by','default',1,'room','[\"alice\"]','put');"
            "INSERT INTO perception_state(tenant_id,cognizer_id,theme_id,state_dim,state_value,observed_at,position,source_event_id) VALUES"
            "('default','bob','key','location','drawer','2026-06-02T00:00:00Z',0,'s-by');"
            "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
            "('p-by-bob','default','bob','eng-by','2026-06-02T00:00:00Z','default','legacy');"
            "DROP TABLE IF EXISTS holder_read_cutoffs;"
            "DROP TABLE IF EXISTS commitment_transitions;"
            "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
            "DROP TABLE IF EXISTS zvec_vectors;"
            "ALTER TABLE shared_source_events DROP COLUMN resolved_audience_json;"
            "ALTER TABLE shared_source_events DROP COLUMN receipt_version;"
            "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
            "ALTER TABLE statements DROP COLUMN audience_authoritative;"
            "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
            "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
            "DELETE FROM schema_migrations WHERE version >= 42;");
        rw->close();
    }
    {
        auto ro = starling::persistence::SqliteAdapter::open_read_only(
            by_db, starling::persistence::ReadOnlyFreeze::Frozen);
        starling::cognizer::KnowledgeFrontier frontier(*ro);
        EXPECT_TRUE(frontier.visible_engrams_at("default", "bob", "2026-06-05T00:00:00Z")
                        .contains("eng-by"));
        ro->close();
    }
    {
        auto rw = starling::persistence::SqliteAdapter::open(by_db);
        starling::cognizer::KnowledgeFrontier frontier(*rw);
        EXPECT_TRUE(frontier.visible_engrams_at("default", "bob", "2026-06-05T00:00:00Z")
                        .contains("eng-by"));
        sqlite3_stmt* s = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
            rw->connection().raw(),
            "SELECT witness_provenance FROM cognizer_presence_log WHERE id='p-by-bob'",
            -1, &s, nullptr), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(s), SQLITE_ROW);
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(sqlite3_column_text(s, 0))),
                  "authoritative");
        sqlite3_finalize(s);
        rw->close();
    }
    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, V42Round3Checksum03ae4d6UpgradesCleanlyWithoutDrift) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-03ae4d6-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);
    const fs::path db_path = tmp_dir / "v42_03ae4d6.db";

    {
        auto rw = starling::persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();
        // Recreate exact 03ae4d6 Round 3 v42 state: request_sha256 & zvec_vectors.deleted ALREADY present,
        // grounding_acts without 'timeout', version 42 stamped with 753aa066...
        conn.exec(
            "DELETE FROM schema_migrations WHERE version >= 43;"
            "UPDATE schema_migrations "
            "   SET checksum='753aa066328c309a3179eae4e8dcfe47cb4883e05d15533e2008612e6c34de4b' "
            " WHERE version=42;"
            "CREATE TABLE grounding_acts_old ("
            "    id TEXT PRIMARY KEY, "
            "    tenant_id TEXT NOT NULL, "
            "    common_ground_id TEXT NOT NULL, "
            "    act TEXT NOT NULL CHECK (act IN "
            "        ('assert','acknowledge','repair','withdraw','supersede',"
            "         'expire','unground')), "
            "    actor_cognizer_id TEXT, "
            "    statement_id TEXT, "
            "    occurred_at TEXT NOT NULL, "
            "    metadata_json TEXT NOT NULL DEFAULT '{}'"
            ");"
            "DROP TABLE grounding_acts;"
            "ALTER TABLE grounding_acts_old RENAME TO grounding_acts;"
            "CREATE INDEX idx_grounding_acts_cg "
            "    ON grounding_acts(tenant_id, common_ground_id, occurred_at);");
        rw->close();
    }

    {
        auto rw = starling::persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();
        EXPECT_EQ(rw->schema_version(), starling::persistence::MigrationRunner::latest_embedded_version());
        conn.exec(
            "INSERT INTO shared_source_events(tenant_id,event_key,payload_sha256,engram_refs_json,"
            "unit_content_ids_json,documents,turns,audience_rows,seq,created_at,"
            "resolved_audience_json,receipt_version,request_sha256) "
            "VALUES('default','k43-r3','sha','[]','[]',1,1,1,1,'2026-06-01T00:00:00Z','[]',2,'req-v1:r3');"
            "INSERT INTO zvec_vectors(tenant_id,stmt_id,vector_blob,deleted) VALUES('default','s-r3',X'00',1);"
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) "
            "VALUES('ga-to-r3','default','cg1','s-r3','timeout','system','2026-06-02T00:00:00Z');");
        rw->close();
    }
    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, PerceptionPositionCyclicPermutationHugeRowidAndEnterBystander) {
    // 1. P1 #3 + P2 #9: 3-row cyclic permutation (0,1,2)->(1,2,0) detected & repaired,
    //    is_common_knowledge returns latest location, and huge rowid/position does not overflow int64.
    {
        auto adapter = starling::persistence::SqliteAdapter::open(":memory:");
        sqlite3* db = adapter->connection().raw();
        starling::persistence::MigrationRunner(db).migrate_to_latest();
        char* err = nullptr;
        ASSERT_EQ(sqlite3_exec(
            db,
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
            "affect_json,activation,last_accessed,provenance,evidence_json,consolidation_state,review_status,"
            "nesting_depth,created_at,updated_at) VALUES"
            "('cyc-0','default','alice','first_person','cognizer','alice','put','entity','ball','h0','v1','occurred','pos',0.9,'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
            "('cyc-1','default','alice','first_person','cognizer','alice','move','entity','ball','h1','v1','occurred','pos',0.9,'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
            "('cyc-2','default','alice','first_person','cognizer','alice','move','entity','ball','h2','v1','occurred','pos',0.9,'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z');"
            "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
            "('cyc-0','default',1,'box0','[\"alice\"]','put'),"
            "('cyc-1','default',2,'box1','[\"alice\"]','move'),"
            "('cyc-2','default',3,'box2','[\"alice\"]','move');"
            "INSERT INTO perception_state(tenant_id,cognizer_id,theme_id,state_dim,state_value,observed_at,position,source_event_id) VALUES"
            "('default','alice','ball','location','box0','2026-06-01T00:00:01Z',0,'cyc-0'),"
            "('default','alice','ball','location','box1','2026-06-01T00:00:02Z',1,'cyc-1'),"
            "('default','alice','ball','location','box2','2026-06-01T00:00:03Z',2,'cyc-2');",
            nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
        starling::persistence::MigrationRunner(db).migrate_to_latest();

        // Permute cyclically (0,1,2) -> (1,2,0).
        ASSERT_EQ(sqlite3_exec(
            db,
            "UPDATE perception_state SET position = CASE source_event_id "
            "WHEN 'cyc-0' THEN 1 WHEN 'cyc-1' THEN 2 WHEN 'cyc-2' THEN 0 ELSE position END;",
            nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
        starling::persistence::MigrationRunner(db).migrate_to_latest();

        starling::cognizer::KnowledgeFrontier frontier(*adapter);
        const auto ck = starling::tom::mentalizing::is_common_knowledge(
            *adapter, frontier, {"alice"}, "ball", "default", "2026-06-02T00:00:00Z");
        EXPECT_TRUE(ck.is_ck);
        EXPECT_EQ(ck.ck_value, "box2");

        // Huge rowid & position that would overflow int64 weighted SUM in SQL.
        ASSERT_EQ(sqlite3_exec(
            db,
            "INSERT INTO perception_state("
            "rowid,tenant_id,cognizer_id,theme_id,state_dim,state_value,observed_at,position,source_event_id) VALUES"
            "(1000000000,'t-big','bob','key','location','drawer','2026-06-01T00:00:00Z',1000000000,'big-ev');",
            nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
        EXPECT_NO_THROW(starling::persistence::MigrationRunner(db).migrate_to_latest());
    }

    // 2. P2 #8: Physical bystander present at `enter` event (Bo enters -> Ann enters, 3 presence rows)
    //    stays visible in BOTH frozen pre-0042 read AND v41->v44 upgrade!
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-enter-by-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);
    const fs::path enter_db = tmp_dir / "enter.db";
    {
        auto rw = starling::persistence::SqliteAdapter::open(enter_db);
        auto& conn = rw->connection();
        conn.exec(
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
            "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
            "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
            "('eng-bo-ent','default','user_provided','store','standard','public','se1','facade','1','1',0,'[]',1,'hbo','keep','2026-06-01T00:00:00Z'),"
            "('eng-ann-ent','default','user_provided','store','standard','public','se2','facade','1','1',0,'[]',1,'hann','keep','2026-06-01T00:00:00Z');"
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
            "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
            "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
            "('ev-bo-ent','default','cog','first_person','cognizer','Bo','enter','entity','room','he1','v1','occurred','pos',0.9,"
            "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-bo-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
            "('ev-ann-ent','default','cog','first_person','cognizer','Ann','enter','entity','room','he2','v1','occurred','pos',0.9,"
            "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-ann-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
            "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
            "('ev-bo-ent','default',1,'','[\"Bo\"]','enter'),"
            "('ev-ann-ent','default',2,'','[\"Ann\"]','enter');");
        starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
        EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);

        // Downgrade to pre-0042 schema (witness_provenance absent).
        conn.exec(
            "DROP TABLE IF EXISTS holder_read_cutoffs;"
            "DROP TABLE IF EXISTS commitment_transitions;"
            "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
            "DROP TABLE IF EXISTS zvec_vectors;"
            "ALTER TABLE shared_source_events DROP COLUMN resolved_audience_json;"
            "ALTER TABLE shared_source_events DROP COLUMN receipt_version;"
            "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
            "ALTER TABLE statements DROP COLUMN audience_authoritative;"
            "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
            "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
            "DELETE FROM schema_migrations WHERE version >= 42;");
        rw->close();
    }
    {
        auto ro = starling::persistence::SqliteAdapter::open_read_only(
            enter_db, starling::persistence::ReadOnlyFreeze::Frozen);
        starling::cognizer::KnowledgeFrontier frontier(*ro);
        const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
        EXPECT_TRUE(vis.contains("eng-bo-ent"));
        EXPECT_TRUE(vis.contains("eng-ann-ent"));
        EXPECT_FALSE(frontier.visible_engrams_at("default", "Carol", "2026-06-05T00:00:00Z")
                         .contains("eng-ann-ent"));
        ro->close();
    }
    {
        auto rw = starling::persistence::SqliteAdapter::open(enter_db);
        EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);
        EXPECT_EQ(count_rows(rw->connection().raw(),
            "SELECT COUNT(*) FROM cognizer_presence_log WHERE witness_provenance='authoritative'"), 3);
        starling::cognizer::KnowledgeFrontier frontier(*rw);
        EXPECT_TRUE(frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z")
                        .contains("eng-ann-ent"));
        rw->close();
    }
    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, InitialPresenceBystanderAtEnterAndReversedEpisodicSeqRepair) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-bystander-seq-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    // 1. P2-8: Bo starts already present in room1 (Bo places a box in room1 without an earlier enter),
    //    then Ann enters room1 -> BOTH frozen v41 AND upgraded v44 retain Bo's witness row for Ann's enter!
    {
        const fs::path room_db = tmp_dir / "initial_bystander.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(room_db);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-bo-put','default','user_provided','store','standard','public','sp1','facade','1','1',0,'[]',1,'hbp','keep','2026-06-01T00:00:00Z'),"
                "('eng-ann-r1','default','user_provided','store','standard','public','sp2','facade','1','1',0,'[]',1,'har','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-bo-put','default','cog','first_person','cognizer','Bo','put','entity','box','hbp1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-bo-put\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-ann-r1','default','cog','first_person','cognizer','Ann','enter','entity','room1','har1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-ann-r1\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-bo-put','default',1,'room1','[\"Bo\"]','put'),"
                "('ev-ann-r1','default',2,'room1','[\"Ann\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {"Bo"});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);

            // Downgrade to pre-0042 schema (witness_provenance absent).
            conn.exec(
                "DROP TABLE IF EXISTS holder_read_cutoffs;"
                "DROP TABLE IF EXISTS commitment_transitions;"
                "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
                "DROP TABLE IF EXISTS zvec_vectors;"
                "ALTER TABLE shared_source_events DROP COLUMN resolved_audience_json;"
                "ALTER TABLE shared_source_events DROP COLUMN receipt_version;"
                "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
                "ALTER TABLE statements DROP COLUMN audience_authoritative;"
                "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
                "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
                "DELETE FROM schema_migrations WHERE version >= 42;");
            rw->close();
        }
        {
            auto ro = starling::persistence::SqliteAdapter::open_read_only(
                room_db, starling::persistence::ReadOnlyFreeze::Frozen);
            starling::cognizer::KnowledgeFrontier frontier(*ro);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-bo-put"));
            EXPECT_TRUE(vis.contains("eng-ann-r1"));
            ro->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(room_db);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);
            EXPECT_EQ(count_rows(rw->connection().raw(),
                "SELECT COUNT(*) FROM cognizer_presence_log WHERE witness_provenance='authoritative'"), 3);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            EXPECT_TRUE(frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z")
                            .contains("eng-ann-r1"));
            rw->close();
        }
    }

    // 2. Additional P2 #1: 3 equal-timestamp episodic events with seq=1,2,3 (box2), then reverse
    //    episodic_events.seq to 3,2,1 and reopen writable -> signature mismatch repairs perception_state
    //    positions and is_common_knowledge returns box0!
    {
        const fs::path seq_db = tmp_dir / "ep_seq.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(seq_db);
            rw->connection().exec(
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,consolidation_state,review_status,"
                "nesting_depth,created_at,updated_at) VALUES"
                "('eq-0','default','alice','first_person','cognizer','alice','put','entity','ball','h0','v1','occurred','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
                "('eq-1','default','alice','first_person','cognizer','alice','move','entity','ball','h1','v1','occurred','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
                "('eq-2','default','alice','first_person','cognizer','alice','move','entity','ball','h2','v1','occurred','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[]','consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('eq-0','default',1,'box0','[\"alice\"]','put'),"
                "('eq-1','default',2,'box1','[\"alice\"]','move'),"
                "('eq-2','default',3,'box2','[\"alice\"]','move');"
                "INSERT INTO perception_state(tenant_id,cognizer_id,theme_id,state_dim,state_value,observed_at,position,source_event_id) VALUES"
                "('default','alice','ball','location','box0','2026-06-01T00:00:00Z',0,'eq-0'),"
                "('default','alice','ball','location','box1','2026-06-01T00:00:00Z',1,'eq-1'),"
                "('default','alice','ball','location','box2','2026-06-01T00:00:00Z',2,'eq-2');");
            rw->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(seq_db);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto ck = starling::tom::mentalizing::is_common_knowledge(
                *rw, frontier, {"alice"}, "ball", "default", "2026-06-02T00:00:00Z");
            EXPECT_TRUE(ck.is_ck);
            EXPECT_EQ(ck.ck_value, "box2");

            rw->connection().exec(
                "UPDATE episodic_events SET seq = CASE statement_id "
                "WHEN 'eq-0' THEN 3 WHEN 'eq-1' THEN 2 WHEN 'eq-2' THEN 1 ELSE seq END;");
            rw->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(seq_db);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto ck = starling::tom::mentalizing::is_common_knowledge(
                *rw, frontier, {"alice"}, "ball", "default", "2026-06-02T00:00:00Z");
            EXPECT_TRUE(ck.is_ck);
            EXPECT_EQ(ck.ck_value, "box0");
            rw->close();
        }
    }
    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, ShelfBystanderRetainedAcrossUpgradeAndKitchenNegativeControl) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-shelf-bystander-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    auto downgrade_to_v41 = [](starling::persistence::Connection& conn) {
        conn.exec(
            "DROP TABLE IF EXISTS holder_read_cutoffs;"
            "DROP TABLE IF EXISTS commitment_transitions;"
            "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
            "DROP TABLE IF EXISTS zvec_vectors;"
            "ALTER TABLE shared_source_events DROP COLUMN resolved_audience_json;"
            "ALTER TABLE shared_source_events DROP COLUMN receipt_version;"
            "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
            "ALTER TABLE statements DROP COLUMN audience_authoritative;"
            "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
            "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
            "DELETE FROM schema_migrations WHERE version >= 42;");
    };

    // 1. P2-8 positive: Bo places box on "shelf" (no prior enter), then Ann enters "room" ->
    //    BOTH frozen v41 AND upgraded v44 retain all 3 witness rows (Bo observes Ann's enter)!
    {
        const fs::path shelf_db = tmp_dir / "shelf.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(shelf_db);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-bo-shelf','default','user_provided','store','standard','public','ss1','facade','1','1',0,'[]',1,'hs1','keep','2026-06-01T00:00:00Z'),"
                "('eng-ann-room','default','user_provided','store','standard','public','ss2','facade','1','1',0,'[]',1,'hs2','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-bo-shelf','default','cog','first_person','cognizer','Bo','place','entity','box','hbs','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-bo-shelf\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-ann-room','default','cog','first_person','cognizer','Ann','enter','entity','room','har2','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-ann-room\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-bo-shelf','default',1,'shelf','[\"Bo\"]','place'),"
                "('ev-ann-room','default',2,'room','[\"Ann\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {"Bo"});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);
            downgrade_to_v41(conn);
            rw->close();
        }
        {
            auto ro = starling::persistence::SqliteAdapter::open_read_only(
                shelf_db, starling::persistence::ReadOnlyFreeze::Frozen);
            starling::cognizer::KnowledgeFrontier frontier(*ro);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-bo-shelf"));
            EXPECT_TRUE(vis.contains("eng-ann-room"));
            ro->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(shelf_db);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);
            EXPECT_EQ(count_rows(rw->connection().raw(),
                "SELECT COUNT(*) FROM cognizer_presence_log WHERE witness_provenance='authoritative'"), 3);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            EXPECT_TRUE(frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z")
                            .contains("eng-ann-room"));
            rw->close();
        }
    }

    // 2. P2-8 negative control: Bo enters "kitchen", then Ann enters "room" ->
    //    Bo does NOT witness Ann (both frozen v41 and upgraded v44 reject Bo's witness row on eng-ann-neg)!
    {
        const fs::path kit_db = tmp_dir / "kitchen.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(kit_db);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-bo-kit','default','user_provided','store','standard','public','sk1','facade','1','1',0,'[]',1,'hk1','keep','2026-06-01T00:00:00Z'),"
                "('eng-ann-neg','default','user_provided','store','standard','public','sk2','facade','1','1',0,'[]',1,'hk2','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-bo-kit','default','cog','first_person','cognizer','Bo','enter','entity','kitchen','hbk','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-bo-kit\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-ann-neg','default','cog','first_person','cognizer','Ann','enter','entity','room','hak','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-ann-neg\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-bo-kit','default',1,'kitchen','[\"Bo\"]','enter'),"
                "('ev-ann-neg','default',2,'room','[\"Ann\"]','enter');"
                "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
                "('p-bo-kit','default','Bo','eng-bo-kit','2026-06-01T00:00:01Z','default','legacy'),"
                "('p-bo-ann-bogus','default','Bo','eng-ann-neg','2026-06-01T00:00:02Z','default','legacy'),"
                "('p-ann-neg','default','Ann','eng-ann-neg','2026-06-01T00:00:02Z','default','legacy');");
            downgrade_to_v41(conn);
            rw->close();
        }
        {
            auto ro = starling::persistence::SqliteAdapter::open_read_only(
                kit_db, starling::persistence::ReadOnlyFreeze::Frozen);
            starling::cognizer::KnowledgeFrontier frontier(*ro);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-bo-kit"));
            EXPECT_FALSE(vis.contains("eng-ann-neg"));
            ro->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(kit_db);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 2);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-bo-kit"));
            EXPECT_FALSE(vis.contains("eng-ann-neg"));
            rw->close();
        }
    }
    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, UnifiedWitnessSceneSilentBystanderCloseOnShelfAndDepartedOneEventParticipant) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-r8-scene-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    auto downgrade_to_v41 = [](starling::persistence::Connection& conn) {
        conn.exec(
            "DROP TABLE IF EXISTS holder_read_cutoffs;"
            "DROP TABLE IF EXISTS commitment_transitions;"
            "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
            "DROP TABLE IF EXISTS zvec_vectors;"
            "ALTER TABLE shared_source_events DROP COLUMN resolved_audience_json;"
            "ALTER TABLE shared_source_events DROP COLUMN receipt_version;"
            "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
            "ALTER TABLE statements DROP COLUMN audience_authoritative;"
            "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
            "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
            "DELETE FROM schema_migrations WHERE version >= 42;");
    };

    // 1. New P2 #5: Silent initial bystander (initial_present=["Bo"], Ann enters room, Ann places box on shelf)
    //    retains ALL 4 presence rows across frozen v41 AND upgraded v44!
    {
        const fs::path db_path = tmp_dir / "silent_bystander.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-sb-ent','default','user_provided','store','standard','public','sb1','facade','1','1',0,'[]',1,'hsb1','keep','2026-06-01T00:00:00Z'),"
                "('eng-sb-put','default','user_provided','store','standard','public','sb2','facade','1','1',0,'[]',1,'hsb2','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-sb-ent','default','cog','first_person','cognizer','Ann','enter','entity','room','hsbe1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-sb-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-sb-put','default','cog','first_person','cognizer','Ann','place','entity','box','hsbp1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-sb-put\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-sb-ent','default',1,'room','[\"Ann\"]','enter'),"
                "('ev-sb-put','default',2,'shelf','[\"Ann\"]','place');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {"Bo"});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 4);
            downgrade_to_v41(conn);
            rw->close();
        }
        {
            auto ro = starling::persistence::SqliteAdapter::open_read_only(
                db_path, starling::persistence::ReadOnlyFreeze::Frozen);
            starling::cognizer::KnowledgeFrontier frontier(*ro);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-sb-ent"));
            EXPECT_TRUE(vis.contains("eng-sb-put"));
            ro->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 4);
            EXPECT_EQ(count_rows(rw->connection().raw(),
                "SELECT COUNT(*) FROM cognizer_presence_log WHERE witness_provenance='authoritative'"), 4);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-sb-ent"));
            EXPECT_TRUE(vis.contains("eng-sb-put"));
            rw->close();
        }
    }

    // 2. New P2 #6: Ann & Bo enter room, Ann closes box with location="shelf" ->
    //    retains ALL 4 presence rows across frozen v41 AND upgraded v44!
    {
        const fs::path db_path = tmp_dir / "close_on_shelf.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-cs-ent','default','user_provided','store','standard','public','cs1','facade','1','1',0,'[]',1,'hcs1','keep','2026-06-01T00:00:00Z'),"
                "('eng-cs-cls','default','user_provided','store','standard','public','cs2','facade','1','1',0,'[]',1,'hcs2','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-cs-ent','default','cog','first_person','cognizer','Ann','enter','entity','room','hcse1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-cs-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-cs-cls','default','cog','first_person','cognizer','Ann','close','entity','box','hcsc1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-cs-cls\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-cs-ent','default',1,'room','[\"Ann\",\"Bo\"]','enter'),"
                "('ev-cs-cls','default',2,'shelf','[\"Ann\"]','close');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 4);
            downgrade_to_v41(conn);
            rw->close();
        }
        {
            auto ro = starling::persistence::SqliteAdapter::open_read_only(
                db_path, starling::persistence::ReadOnlyFreeze::Frozen);
            starling::cognizer::KnowledgeFrontier frontier(*ro);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-cs-ent"));
            EXPECT_TRUE(vis.contains("eng-cs-cls"));
            ro->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 4);
            EXPECT_EQ(count_rows(rw->connection().raw(),
                "SELECT COUNT(*) FROM cognizer_presence_log WHERE witness_provenance='authoritative'"), 4);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-cs-ent"));
            EXPECT_TRUE(vis.contains("eng-cs-cls"));
            rw->close();
        }
    }

    // 3. New P2 #7: Departed one-event participant (Bo leaves, participates in shelf placement, Cy enters) ->
    //    rejects stale Bo-on-Cy-entry witness row in BOTH frozen v41 AND upgraded v44!
    {
        const fs::path db_path = tmp_dir / "departed_participant.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-dp-ent','default','user_provided','store','standard','public','dp1','facade','1','1',0,'[]',1,'hdp1','keep','2026-06-01T00:00:00Z'),"
                "('eng-dp-lv','default','user_provided','store','standard','public','dp2','facade','1','1',0,'[]',1,'hdp2','keep','2026-06-01T00:00:00Z'),"
                "('eng-dp-put','default','user_provided','store','standard','public','dp3','facade','1','1',0,'[]',1,'hdp3','keep','2026-06-01T00:00:00Z'),"
                "('eng-dp-cy','default','user_provided','store','standard','public','dp4','facade','1','1',0,'[]',1,'hdp4','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-dp-ent','default','cog','first_person','cognizer','Bo','enter','entity','room','hdpe1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-dp-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-dp-lv','default','cog','first_person','cognizer','Bo','leave','entity','room','hdpl1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-dp-lv\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
                "('ev-dp-put','default','cog','first_person','cognizer','Bo','place','entity','box','hdpp1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[{\"engram_id\":\"eng-dp-put\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z'),"
                "('ev-dp-cy','default','cog','first_person','cognizer','Cy','enter','entity','room','hdpc1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:04Z',0.5,'{}',0.0,'2026-06-01T00:00:04Z','user_input','[{\"engram_id\":\"eng-dp-cy\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:04Z','2026-06-01T00:00:04Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-dp-ent','default',1,'room','[\"Bo\"]','enter'),"
                "('ev-dp-lv','default',2,'room','[\"Bo\"]','leave'),"
                "('ev-dp-put','default',3,'shelf','[\"Bo\"]','place'),"
                "('ev-dp-cy','default',4,'room','[\"Cy\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
            // Inject stale legacy row claiming Bo witnessed Cy's entry after Bo left.
            conn.exec(
                "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
                "('p-dp-stale-bo','default','Bo','eng-dp-cy','2026-06-01T00:00:04Z','default','legacy');");
            downgrade_to_v41(conn);
            rw->close();
        }
        {
            auto ro = starling::persistence::SqliteAdapter::open_read_only(
                db_path, starling::persistence::ReadOnlyFreeze::Frozen);
            starling::cognizer::KnowledgeFrontier frontier(*ro);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-dp-put"));
            EXPECT_FALSE(vis.contains("eng-dp-cy"));
            ro->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-dp-put"));
            EXPECT_FALSE(vis.contains("eng-dp-cy"));
            EXPECT_EQ(count_rows(rw->connection().raw(),
                "SELECT COUNT(*) FROM cognizer_presence_log WHERE cognizer_id='Bo' AND engram_id='eng-dp-cy'"), 0);
            rw->close();
        }
    }
    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, NeverPresentOneEventObserverRejectedAndArchivedV44DatabasesSelfHealOnReopen) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-r9-heal-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    auto downgrade_to_v41 = [](starling::persistence::Connection& conn) {
        conn.exec(
            "DROP TABLE IF EXISTS holder_read_cutoffs;"
            "DROP TABLE IF EXISTS commitment_transitions;"
            "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
            "DROP TABLE IF EXISTS zvec_vectors;"
            "ALTER TABLE shared_source_events DROP COLUMN resolved_audience_json;"
            "ALTER TABLE shared_source_events DROP COLUMN receipt_version;"
            "ALTER TABLE shared_source_events DROP COLUMN request_sha256;"
            "ALTER TABLE statements DROP COLUMN audience_authoritative;"
            "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
            "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
            "DELETE FROM schema_migrations WHERE version >= 42;");
    };

    // 1. Round 9 Finding #7: Bo never entered, missed Ann's first placement (initial_present={"Ann"}),
    //    participated in second placement (Ann+Bo), then Cy enters -> stale Bo-on-Cy-entry rejected
    //    across BOTH frozen v41 AND upgraded v44!
    {
        const fs::path db_path = tmp_dir / "never_present_observer.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-np-p1','default','user_provided','store','standard','public','np1','facade','1','1',0,'[]',1,'hnp1','keep','2026-06-01T00:00:00Z'),"
                "('eng-np-p2','default','user_provided','store','standard','public','np2','facade','1','1',0,'[]',1,'hnp2','keep','2026-06-01T00:00:00Z'),"
                "('eng-np-cy','default','user_provided','store','standard','public','np3','facade','1','1',0,'[]',1,'hnp3','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-np-p1','default','cog','first_person','cognizer','Ann','place','entity','box1','hnpp1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-np-p1\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-np-p2','default','cog','first_person','cognizer','Ann','place','entity','box2','hnpp2','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-np-p2\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
                "('ev-np-cy','default','cog','first_person','cognizer','Cy','enter','entity','room','hnpc1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[{\"engram_id\":\"eng-np-cy\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-np-p1','default',1,'shelf1','[\"Ann\"]','place'),"
                "('ev-np-p2','default',2,'shelf2','[\"Ann\",\"Bo\"]','place'),"
                "('ev-np-cy','default',3,'room','[\"Cy\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {"Ann"});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 5);

            // Inject stale legacy witness claiming Bo observed Cy entering.
            conn.exec(
                "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
                "('p-np-stale-bo','default','Bo','eng-np-cy','2026-06-01T00:00:03Z','default','legacy');");
            downgrade_to_v41(conn);
            rw->close();
        }
        {
            auto ro = starling::persistence::SqliteAdapter::open_read_only(
                db_path, starling::persistence::ReadOnlyFreeze::Frozen);
            starling::cognizer::KnowledgeFrontier frontier(*ro);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_FALSE(vis.contains("eng-np-p1"));
            EXPECT_TRUE(vis.contains("eng-np-p2"));
            EXPECT_FALSE(vis.contains("eng-np-cy"));
            ro->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 5);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-np-p2"));
            EXPECT_FALSE(vis.contains("eng-np-cy"));
            rw->close();
        }
    }

    // 2. Round 9 Finding #9: Already-materialized v44 databases (simulated Round 8 kitchen,
    //    departed-participant, silent-bystander, close-on-shelf) self-heal on writable reopen!
    // 2a. Archived Round 8 v44 kitchen: erroneous authoritative Bo row on Ann's room entry is pruned.
    {
        const fs::path db_path = tmp_dir / "r8_v44_kitchen.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            rw->connection().exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-k-bo','default','user_provided','store','standard','public','rk1','facade','1','1',0,'[]',1,'hrk1','keep','2026-06-01T00:00:00Z'),"
                "('eng-k-ann','default','user_provided','store','standard','public','rk2','facade','1','1',0,'[]',1,'hrk2','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-k-bo','default','cog','first_person','cognizer','Bo','enter','entity','kitchen','hrkb','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-k-bo\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-k-ann','default','cog','first_person','cognizer','Ann','enter','entity','room','hrka','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-k-ann\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-k-bo','default',1,'kitchen','[\"Bo\"]','enter'),"
                "('ev-k-ann','default',2,'room','[\"Ann\"]','enter');"
                "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
                "('p-k-bo','default','Bo','eng-k-bo','2026-06-01T00:00:01Z','default','authoritative'),"
                "('p-k-bo-err','default','Bo','eng-k-ann','2026-06-01T00:00:02Z','default','authoritative'),"
                "('p-k-ann','default','Ann','eng-k-ann','2026-06-01T00:00:02Z','default','authoritative');"
                "DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';");
            rw->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 2);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-k-bo"));
            EXPECT_FALSE(vis.contains("eng-k-ann"));
            rw->close();
        }
    }

    // 2b. Archived Round 8 v44 departed-participant: erroneous authoritative Bo row on Cy's entry is pruned.
    {
        const fs::path db_path = tmp_dir / "r8_v44_departed.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-d8-ent','default','user_provided','store','standard','public','d81','facade','1','1',0,'[]',1,'hd81','keep','2026-06-01T00:00:00Z'),"
                "('eng-d8-lv','default','user_provided','store','standard','public','d82','facade','1','1',0,'[]',1,'hd82','keep','2026-06-01T00:00:00Z'),"
                "('eng-d8-put','default','user_provided','store','standard','public','d83','facade','1','1',0,'[]',1,'hd83','keep','2026-06-01T00:00:00Z'),"
                "('eng-d8-cy','default','user_provided','store','standard','public','d84','facade','1','1',0,'[]',1,'hd84','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-d8-ent','default','cog','first_person','cognizer','Bo','enter','entity','room','hd8e1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-d8-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-d8-lv','default','cog','first_person','cognizer','Bo','leave','entity','room','hd8l1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-d8-lv\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
                "('ev-d8-put','default','cog','first_person','cognizer','Bo','place','entity','box','hd8p1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[{\"engram_id\":\"eng-d8-put\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z'),"
                "('ev-d8-cy','default','cog','first_person','cognizer','Cy','enter','entity','room','hd8c1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:04Z',0.5,'{}',0.0,'2026-06-01T00:00:04Z','user_input','[{\"engram_id\":\"eng-d8-cy\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:04Z','2026-06-01T00:00:04Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-d8-ent','default',1,'room','[\"Bo\"]','enter'),"
                "('ev-d8-lv','default',2,'room','[\"Bo\"]','leave'),"
                "('ev-d8-put','default',3,'shelf','[\"Bo\"]','place'),"
                "('ev-d8-cy','default',4,'room','[\"Cy\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
            conn.exec(
                "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
                "('p-d8-err-bo','default','Bo','eng-d8-cy','2026-06-01T00:00:04Z','default','authoritative');"
                "DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';");
            rw->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(),
                "SELECT COUNT(*) FROM cognizer_presence_log WHERE cognizer_id='Bo' AND engram_id='eng-d8-cy'"), 0);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-d8-put"));
            EXPECT_FALSE(vis.contains("eng-d8-cy"));
            rw->close();
        }
    }

    // 2c. Archived Round 8 v44 silent-bystander (3 rows, missing Bo on Ann's enter) heals to 4 rows!
    {
        const fs::path db_path = tmp_dir / "r8_v44_silent_bystander.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-sb8-ent','default','user_provided','store','standard','public','sb81','facade','1','1',0,'[]',1,'hsb81','keep','2026-06-01T00:00:00Z'),"
                "('eng-sb8-put','default','user_provided','store','standard','public','sb82','facade','1','1',0,'[]',1,'hsb82','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-sb8-ent','default','cog','first_person','cognizer','Ann','enter','entity','room','hsb8e','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-sb8-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-sb8-put','default','cog','first_person','cognizer','Ann','place','entity','box','hsb8p','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-sb8-put\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-sb8-ent','default',1,'room','[\"Ann\"]','enter'),"
                "('ev-sb8-put','default',2,'shelf','[\"Ann\"]','place');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {"Bo"});
            // Simulate Round 8 having pruned Bo's valid witness row on eng-sb8-ent.
            conn.exec(
                "DELETE FROM cognizer_presence_log WHERE cognizer_id='Bo' AND engram_id='eng-sb8-ent';"
                "DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';");
            ASSERT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);
            rw->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 4);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-sb8-ent"));
            EXPECT_TRUE(vis.contains("eng-sb8-put"));
            rw->close();
        }
    }

    // 2d. Archived Round 8 v44 close-on-shelf (3 rows, missing Bo on Ann's close) heals to 4 rows!
    {
        const fs::path db_path = tmp_dir / "r8_v44_close_on_shelf.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-cs8-ent','default','user_provided','store','standard','public','cs81','facade','1','1',0,'[]',1,'hcs81','keep','2026-06-01T00:00:00Z'),"
                "('eng-cs8-cls','default','user_provided','store','standard','public','cs82','facade','1','1',0,'[]',1,'hcs82','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-cs8-ent','default','cog','first_person','cognizer','Ann','enter','entity','room','hcs8e','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-cs8-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-cs8-cls','default','cog','first_person','cognizer','Ann','close','entity','box','hcs8c','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-cs8-cls\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-cs8-ent','default',1,'room','[\"Ann\",\"Bo\"]','enter'),"
                "('ev-cs8-cls','default',2,'shelf','[\"Ann\"]','close');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
            // Simulate Round 8 having pruned Bo's valid witness row on eng-cs8-cls.
            conn.exec(
                "DELETE FROM cognizer_presence_log WHERE cognizer_id='Bo' AND engram_id='eng-cs8-cls';"
                "DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';");
            ASSERT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);
            rw->close();
        }
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 4);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            const auto vis = frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z");
            EXPECT_TRUE(vis.contains("eng-cs8-ent"));
            EXPECT_TRUE(vis.contains("eng-cs8-cls"));
            rw->close();
        }
    }

    fs::remove_all(tmp_dir);
}

TEST(MigrationRunner, FreshV44StrictWitnessesStayStableAcrossReopensAndCrossRoomParticipantRejected) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() /
        ("starling-mig-r10-stable-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    // 1. Round 10 P2 #8: Fresh v44 DB with reconstruct_strict(T, {"Bo"}) stays 2->2->2 across reopens!
    {
        const fs::path db_path = tmp_dir / "fresh_v44_bo.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-r10-ent','default','user_provided','store','standard','public','r10-1','facade','1','1',0,'[]',1,'hr10-1','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-r10-ent','default','cog','first_person','cognizer','Ann','enter','entity','room','hr10e','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-r10-ent\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-r10-ent','default',1,'room','[\"Ann\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {"Bo"});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 2);
            rw->close();
        }
        for (int reopen = 0; reopen < 2; ++reopen) {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 2)
                << "reopen=" << reopen;
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            EXPECT_TRUE(frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z")
                            .contains("eng-r10-ent"));
            rw->close();
        }
    }

    // 2. Round 10 P2 #8: Fresh v44 DB with empty initial_present stays 5->5->5 across reopens!
    {
        const fs::path db_path = tmp_dir / "fresh_v44_empty_cast.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-ec-1','default','user_provided','store','standard','public','ec1','facade','1','1',0,'[]',1,'hec1','keep','2026-06-01T00:00:00Z'),"
                "('eng-ec-2','default','user_provided','store','standard','public','ec2','facade','1','1',0,'[]',1,'hec2','keep','2026-06-01T00:00:00Z'),"
                "('eng-ec-3','default','user_provided','store','standard','public','ec3','facade','1','1',0,'[]',1,'hec3','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-ec-1','default','cog','first_person','cognizer','Bo','place','entity','box1','hece1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-ec-1\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-ec-2','default','cog','first_person','cognizer','Ann','enter','entity','room','hece2','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-ec-2\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
                "('ev-ec-3','default','cog','first_person','cognizer','Ann','place','entity','box2','hece3','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[{\"engram_id\":\"eng-ec-3\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-ec-1','default',1,'shelf','[\"Bo\"]','place'),"
                "('ev-ec-2','default',2,'room','[\"Ann\",\"Cy\"]','enter'),"
                "('ev-ec-3','default',3,'shelf','[\"Ann\"]','place');");
            // ev-ec-1: {Bo}(1), ev-ec-2: {Ann,Cy}(2), ev-ec-3: {Ann,Cy}(2) => 5 rows!
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 5);
            rw->close();
        }
        for (int reopen = 0; reopen < 2; ++reopen) {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 5)
                << "reopen=" << reopen;
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            EXPECT_FALSE(frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z")
                             .contains("eng-ec-2"));
            rw->close();
        }
    }

    // 3. Round 10 P2 #9: Cross-room placement listing Bo in participants_json stays 3->3->3 across
    //    reconstruct_strict, archived v44 reconciliation, and writable reopen!
    {
        const fs::path db_path = tmp_dir / "cross_room_participant.db";
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
                "('eng-cr-bo','default','user_provided','store','standard','public','cr1','facade','1','1',0,'[]',1,'hcr1','keep','2026-06-01T00:00:00Z'),"
                "('eng-cr-ann','default','user_provided','store','standard','public','cr2','facade','1','1',0,'[]',1,'hcr2','keep','2026-06-01T00:00:00Z'),"
                "('eng-cr-put','default','user_provided','store','standard','public','cr3','facade','1','1',0,'[]',1,'hcr3','keep','2026-06-01T00:00:00Z');"
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ev-cr-bo','default','cog','first_person','cognizer','Bo','enter','entity','kitchen','hcre1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-cr-bo\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ev-cr-ann','default','cog','first_person','cognizer','Ann','enter','entity','room','hcre2','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-cr-ann\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
                "('ev-cr-put','default','cog','first_person','cognizer','Ann','place','entity','box','hcre3','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[{\"engram_id\":\"eng-cr-put\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ev-cr-bo','default',1,'kitchen','[\"Bo\"]','enter'),"
                "('ev-cr-ann','default',2,'room','[\"Ann\"]','enter'),"
                "('ev-cr-put','default',3,'shelf','[\"Ann\",\"Bo\"]','place');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3);
            // Force one-time episodic reconciliation on reopen to verify knowledge_frontier agrees!
            conn.exec("DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';");
            rw->close();
        }
        for (int reopen = 0; reopen < 2; ++reopen) {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(count_rows(rw->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 3)
                << "reopen=" << reopen;
            const auto w = starling::cognizer::evaluate_engram_witness(
                rw->connection().raw(), "default", "Bo", "eng-cr-put", /*trust_presence_log=*/false);
            EXPECT_FALSE(w.authorized);
            starling::cognizer::KnowledgeFrontier frontier(*rw);
            EXPECT_FALSE(frontier.visible_engrams_at("default", "Bo", "2026-06-05T00:00:00Z")
                             .contains("eng-cr-put"));
            rw->close();
        }
    }

    // Round 12 P2 #10: Paired v41 initial-cast archives (Ann enters, Bo places milk, Cy enters).
    // With Bo initially present (7 witnesses), BOTH frozen read and writable migration preserve all 7.
    // With empty initial cast (5 witnesses), BOTH frozen read and writable migration stay at 5.
    for (bool with_bo : {true, false}) {
        const std::string tag = with_bo ? "with_bo" : "without_bo";
        const std::string db_path = (tmp_dir / ("v41_" + tag + ".db")).string();
        {
            auto rw = starling::persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('ic1','default','cog','first_person','cognizer','ann','enter','entity','kitchen','hic1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-ic1\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('ic2','default','cog','first_person','cognizer','bo','place','entity','milk','hic2','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-ic2\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
                "('ic3','default','cog','first_person','cognizer','cy','enter','entity','kitchen','hic3','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[{\"engram_id\":\"eng-ic3\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('ic1','default',1,'kitchen','[\"ann\"]','enter'),"
                "('ic2','default',2,'fridge','[\"bo\"]','place'),"
                "('ic3','default',3,'kitchen','[\"cy\"]','enter');");
            std::vector<std::string> init_cast;
            if (with_bo) init_cast.push_back("bo");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", init_cast);
            const int expected = with_bo ? 7 : 5;
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), expected) << tag;
            // Downgrade provenance to legacy v41 state & clear one-time reconciliation marker.
            conn.exec(
                "UPDATE cognizer_presence_log SET witness_provenance='legacy';"
                "DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';"
                "DELETE FROM migration_data_state WHERE name='reconcile_legacy_frontier_grants_v1';");
            // Validate frozen-read semantics (trust_presence_log=false, require_proven_initial=false).
            EXPECT_EQ(starling::cognizer::evaluate_engram_witness(
                          conn.raw(), "default", "bo", "eng-ic1", /*trust_presence_log=*/false).authorized,
                      with_bo)
                << tag;
            // Validate synthesis semantics (require_proven_initial=true) does NOT invent bo for without_bo.
            EXPECT_FALSE(starling::cognizer::evaluate_engram_witness(
                             conn.raw(), "default", "bo", "eng-ic1",
                             /*trust_presence_log=*/false, /*require_proven_initial=*/true).authorized)
                << tag;
            EXPECT_FALSE(starling::cognizer::evaluate_engram_witness(
                             conn.raw(), "default", "bo", "eng-ic3",
                             /*trust_presence_log=*/false, /*require_proven_initial=*/true).authorized)
                << tag;
            rw->close();
        }
        // Reopen writable triggers legacy migration reconciliation: MUST keep exact 7 vs 5!
        auto rw2 = starling::persistence::SqliteAdapter::open(db_path);
        const int expected = with_bo ? 7 : 5;
        EXPECT_EQ(count_rows(rw2->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"),
                  expected)
            << tag;
        starling::cognizer::KnowledgeFrontier frontier(*rw2);
        const auto bo_vis = frontier.visible_engrams_at("default", "bo", "2026-06-05T00:00:00Z");
        EXPECT_EQ(bo_vis.contains("eng-ic1"), with_bo) << tag;
        EXPECT_TRUE(bo_vis.contains("eng-ic2")) << tag;
        EXPECT_EQ(bo_vis.contains("eng-ic3"), with_bo) << tag;
        rw2->close();
    }

    // Round 13 P2 #8: (a) entrance-only & leave initial-Bo v41 archives preserve all genuine
    // initial witnesses (5/5 and 6/6), AND (b) an isolated stale v41 row ('bo', 'eng-ic1') in
    // the empty-cast placement archive is rejected and pruned (5/5, not promoted to 6).
    {
        // (a) Entrance-only with initial=['bo'] (5 witnesses).
        const std::string ent_path = (tmp_dir / "v41_entrances_bo.db").string();
        {
            auto rw = starling::persistence::SqliteAdapter::open(ent_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('en1','default','cog','first_person','cognizer','ann','enter','entity','room','hen1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-en1\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('en2','default','cog','first_person','cognizer','cy','enter','entity','room','hen2','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-en2\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('en1','default',1,'room','[\"ann\"]','enter'),"
                "('en2','default',2,'room','[\"cy\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {"bo"});
            EXPECT_EQ(count_rows(conn.raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 5);
            conn.exec(
                "UPDATE cognizer_presence_log SET witness_provenance='legacy';"
                "DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';"
                "DELETE FROM migration_data_state WHERE name='reconcile_legacy_frontier_grants_v1';");
            rw->close();
        }
        auto rw_ent = starling::persistence::SqliteAdapter::open(ent_path);
        EXPECT_EQ(count_rows(rw_ent->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 5);
        rw_ent->close();

        // (b) Stale future-role row ('bo', 'eng-sf1') injected into empty-cast placement archive.
        const std::string sf_path = (tmp_dir / "v41_stale_future_role.db").string();
        {
            auto rw = starling::persistence::SqliteAdapter::open(sf_path);
            auto& conn = rw->connection();
            conn.exec(
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
                "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
                "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
                "('sf1','default','cog','first_person','cognizer','ann','enter','entity','room','hsf1','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:01Z',0.5,'{}',0.0,'2026-06-01T00:00:01Z','user_input','[{\"engram_id\":\"eng-sf1\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:01Z','2026-06-01T00:00:01Z'),"
                "('sf2','default','cog','first_person','cognizer','bo','place','entity','box','hsf2','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z','user_input','[{\"engram_id\":\"eng-sf2\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z'),"
                "('sf3','default','cog','first_person','cognizer','cy','enter','entity','room','hsf3','v1','occurred','pos',0.9,"
                "'2026-06-01T00:00:03Z',0.5,'{}',0.0,'2026-06-01T00:00:03Z','user_input','[{\"engram_id\":\"eng-sf3\"}]','[]',0,'consolidated','approved',0,'2026-06-01T00:00:03Z','2026-06-01T00:00:03Z');"
                "INSERT INTO episodic_events(statement_id,tenant_id,seq,location,participants_json,action_raw) VALUES"
                "('sf1','default',1,'room','[\"ann\"]','enter'),"
                "('sf2','default',2,'shelf','[\"bo\"]','place'),"
                "('sf3','default',3,'room','[\"cy\"]','enter');");
            starling::cognizer::PerceptionReconstructor(conn, *rw).reconstruct_strict("default", {});
            conn.exec(
                "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) "
                "VALUES('p-stale-bo','default','bo','eng-sf1','2026-06-01T00:00:01Z','default','legacy');"
                "UPDATE cognizer_presence_log SET witness_provenance='legacy';"
                "DELETE FROM migration_data_state WHERE name='reconcile_episodic_witnesses_v2';"
                "DELETE FROM migration_data_state WHERE name='reconcile_legacy_frontier_grants_v1';");
            rw->close();
        }
        auto rw_sf = starling::persistence::SqliteAdapter::open(sf_path);
        EXPECT_EQ(count_rows(rw_sf->connection().raw(), "SELECT COUNT(*) FROM cognizer_presence_log"), 5);
        starling::cognizer::KnowledgeFrontier sf_frontier(*rw_sf);
        const auto sf_bo = sf_frontier.visible_engrams_at("default", "bo", "2026-06-05T00:00:00Z");
        EXPECT_FALSE(sf_bo.contains("eng-sf1"));
        EXPECT_TRUE(sf_bo.contains("eng-sf2"));
        EXPECT_FALSE(sf_bo.contains("eng-sf3"));
        rw_sf->close();
    }

    fs::remove_all(tmp_dir);
}
