// test_common_ground_read.cpp -- P2.e CommonGroundContainer.read
#include "starling/neocortex/common_ground_container.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/tom/common_ground.hpp"
#include <gtest/gtest.h>
#include <sqlite3.h>
#include <string>

using starling::neocortex::CommonGroundContainer;
using starling::neocortex::CommonGroundView;
using starling::persistence::Connection;
using starling::persistence::SqliteAdapter;

namespace {
void seed_stmt(sqlite3* db, const std::string& id, const std::string& obj,
               const std::string& perceived_by_json = R"(["alice","bob"])",
               int audience_authoritative = 1) {
    std::string s =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,"
        "canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
        "affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
        "consolidation_state,review_status,created_at,updated_at) VALUES('" + id +
        "','default','alice','first_person','cognizer','bob','knows','str','" + obj + "','" +
        std::string(64,'a') + "','v1','believes','pos',0.9,'2026-06-01T09:00:00Z',0.5,'{}',0.0,"
        "'2026-06-01T09:00:00Z','user_input','" + perceived_by_json + "'," +
        std::to_string(audience_authoritative) +
        ",'consolidated','approved','2026-06-01T09:00:00Z','2026-06-01T09:00:00Z')";
    sqlite3_exec(db, s.c_str(), nullptr, nullptr, nullptr);
}
// common_ground columns: id, tenant_id, statement_id, status, parties_json,
// grounded_at, last_confirmed_at, superseded_by, expired_at, audit_actor,
// created_at, updated_at  (parties_json has DEFAULT '[]'; others nullable)
void seed_cg(sqlite3* db, const std::string& sid, const std::string& status) {
    // P3.a2 起 pair 形 cg_ref("alice::bob")按 parties 过滤,种子行必须挂
    // 对应 parties(此前 DEFAULT '[]' 依赖全租户镜像缺陷,roadmap 登记修复)。
    std::string s = "INSERT INTO common_ground(id,tenant_id,statement_id,status,"
        "parties_json,created_at,updated_at)"
        " VALUES('cg-" + sid + "','default','" + sid + "','" + status +
        "','[\"alice\",\"bob\"]','2026-06-01T09:00:00Z','2026-06-01T09:00:00Z')";
    sqlite3_exec(db, s.c_str(), nullptr, nullptr, nullptr);
}

void seed_cg_parties(sqlite3* db, const std::string& id,
                     const std::string& sid, const std::string& parties_json) {
    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,"
        "created_at,updated_at) VALUES(?,'default',?,'grounded',?,"
        "'2026-06-01T09:00:00Z','2026-06-01T09:00:00Z')";
    ASSERT_EQ(SQLITE_OK, sqlite3_prepare_v2(db, sql, -1, &raw, nullptr));
    sqlite3_bind_text(raw, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 2, sid.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 3, parties_json.c_str(), -1, SQLITE_TRANSIENT);
    EXPECT_EQ(SQLITE_DONE, sqlite3_step(raw));
    sqlite3_finalize(raw);
}
}  // namespace

TEST(CommonGroundRead, RebuildThenRead) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s1", "auth");
    seed_cg(db, "s1", "grounded");
    CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", "alice::bob", "2026-06-01T09:00:00Z");

    CommonGroundView v = cg.read(conn, "default", "alice::bob");
    EXPECT_TRUE(v.found);
    ASSERT_EQ(v.grounded.size(), 1u);
    EXPECT_NE(v.grounded[0].find("auth"), std::string::npos);  // rendered contains object
}

TEST(CommonGroundRead, MissingReturnsNotFound) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    CommonGroundContainer cg(*adapter);
    CommonGroundView v = cg.read(conn, "default", "none::none");
    EXPECT_FALSE(v.found);
}

TEST(CommonGroundRead, PartyLookupTreatsSqlWildcardsLiterally) {
    auto adapter = SqliteAdapter::open(":memory:");
    sqlite3* db = adapter->connection().raw();
    seed_stmt(db, "wild", "exact", R"(["a%","b_"])");
    seed_stmt(db, "lookalike", "wrong", R"(["ax","bZ"])");
    seed_cg_parties(db, "cg-wild", "wild", R"(["a%","b_"])" );
    seed_cg_parties(db, "cg-lookalike", "lookalike", R"(["ax","bZ"])" );

    const auto rows = starling::tom::common_ground::query(
        *adapter, "a%", "b_", "default", "2026-06-01T10:00:00Z");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].statement_id, "wild");
}

TEST(CommonGroundRead, ExcludesPoisonedUnwitnessedOrForgottenRows) {
    auto adapter = SqliteAdapter::open(":memory:");
    sqlite3* db = adapter->connection().raw();
    seed_stmt(db, "ok-shared", "shared fact", R"(["alice","bob"])");
    seed_stmt(db, "alice-only", "alice secret", R"(["alice"])");
    seed_stmt(db, "forgotten-shared", "forgotten secret", R"(["alice","bob"])");
    sqlite3_exec(db, "UPDATE statements SET consolidation_state='forgotten' WHERE id='forgotten-shared'",
                 nullptr, nullptr, nullptr);
    seed_cg(db, "ok-shared", "grounded");
    seed_cg(db, "alice-only", "grounded");
    seed_cg(db, "forgotten-shared", "grounded");

    const auto rows = starling::tom::common_ground::query(
        *adapter, "bob", "alice", "default", "2026-06-01T10:00:00Z");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].statement_id, "ok-shared");
}

TEST(CommonGroundRead, HistoricalNonAuthoritativeRequiresIndependentTimelyWitness) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    sqlite3* db = conn.raw();
    // Legacy row (audience_authoritative=0) claiming ["alice","bob"] in perceived_by_json.
    seed_stmt(db, "s-leg-cg", "legacy fact", R"(["alice","bob"])", /*audience_authoritative=*/0);
    sqlite3_exec(db,
        "UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-leg-cg\"}]' WHERE id='s-leg-cg';"
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-leg-cg','default','user_provided','store','standard','public','src-cg',"
        "'facade','1','1',0,'[]',1,'hcg','keep','2026-06-01T09:00:00Z');",
        nullptr, nullptr, nullptr);
    seed_cg(db, "s-leg-cg", "grounded");

    // Without independent witness for BOTH alice and bob, legacy inferred audience must be excluded.
    EXPECT_TRUE(starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-02T00:00:00Z").empty());
    CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    const auto empty_view = cg.read(conn, "default", "alice::bob");
    EXPECT_TRUE(empty_view.found);
    EXPECT_TRUE(empty_view.grounded.empty());

    // Authoritative presence witness arrives only at T2 = 2026-06-05T00:00:00Z.
    sqlite3_exec(db,
        "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
        "('p-cg-a','default','alice','eng-leg-cg','2026-06-01T09:00:00Z','default','authoritative'),"
        "('p-cg-b','default','bob','eng-leg-cg','2026-06-05T00:00:00Z','default','authoritative');",
        nullptr, nullptr, nullptr);

    EXPECT_TRUE(starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-04T00:00:00Z").empty());
    const auto visible = starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z");
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0].statement_id, "s-leg-cg");

    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    EXPECT_EQ(cg.read(conn, "default", "alice::bob").grounded.size(), 1u);
}
