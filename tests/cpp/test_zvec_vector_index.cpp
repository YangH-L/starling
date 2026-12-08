// P3.b1 phase 5 Task 5.2: ZvecVectorIndex parity vs SqliteBlobVectorIndex。
// 仅 STARLING_VECTOR_ZVEC=ON 编译/链接(见 tests/cpp/CMakeLists.txt)。验证 zvec
// 后端的 insert/search_topk/remove 与 SQLite 后端 scope 过滤 + 召回一致。
#include "starling/vector/zvec_vector_index.hpp"
#include "starling/vector/zvec_primary_key.hpp"
#include "starling/memory/memory_ops.hpp"
#include "starling/vector/vector_index.hpp"

#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <unistd.h>
#include <unordered_set>

namespace starling::vector {
namespace {

std::unique_ptr<persistence::SqliteAdapter> make_adapter() {
    auto a = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(a->connection().raw()).migrate_to_latest();
    return a;
}

// 种一行 statements(覆盖 scope 关心的 holder/perspective/state/review)。
void seed_stmt(persistence::Connection& conn, const char* id, const char* holder,
               const char* state, const char* review = "approved",
               const char* tenant = "default",
               const char* provenance = "user_input",
               const char* object_kind = "str") {
    char sql[1200];
    std::snprintf(sql, sizeof(sql),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,nesting_depth,"
        "created_at,updated_at) VALUES("
        "'%s','%s','%s','FIRST_PERSON','cognizer','subj','knows','%s','o-%s',"
        "'h-%s','v1','KNOWS','POS',0.9,'2026-06-10T00:00:00Z',0.5,'{}',0.3,"
        "'2026-06-10T00:00:00Z','%s','[]','%s','%s',0,"
        "'2026-06-10T00:00:00Z','2026-06-10T00:00:00Z')",
        id, tenant, holder, object_kind, id, id, provenance, state, review);
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(), sql, nullptr, nullptr, &err), SQLITE_OK)
        << (err ? err : "");
}

std::string temp_coll(const char* name) {
    return (std::filesystem::temp_directory_path() /
            (std::string("starling_zvec_") + name + "_" +
             std::to_string(::getpid())))
        .string();
}

std::set<std::string> id_set(const std::vector<ScoredId>& rows) {
    std::set<std::string> s;
    for (const auto& r : rows) s.insert(r.stmt_id);
    return s;
}

}  // namespace

// scope 过滤 + 召回 parity:两后端都过滤 volatile,返回相同 consolidated 集合。
TEST(ZvecVectorIndex, ParityScopeVisibilityAndRecall) {
    auto a = make_adapter();
    auto& conn = a->connection();
    seed_stmt(conn, "s1", "cog-self", "consolidated");
    seed_stmt(conn, "s2", "cog-self", "consolidated");
    seed_stmt(conn, "s3", "cog-self", "volatile");  // visible_only 过滤掉

    SqliteBlobVectorIndex sqlite_idx;
    const std::string coll = temp_coll("parity");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    auto& zvec_idx = *zvp;

    const std::vector<float> v1{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> v2{0.0f, 1.0f, 0.0f, 0.0f};
    const std::vector<float> v3{1.0f, 0.0f, 0.0f, 0.0f};  // 近 query 但 volatile
    for (VectorIndex* idx : {static_cast<VectorIndex*>(&sqlite_idx),
                             static_cast<VectorIndex*>(&zvec_idx)}) {
        idx->insert(conn, "s1", "default", v1);
        idx->insert(conn, "s2", "default", v2);
        idx->insert(conn, "s3", "default", v3);
    }

    SearchScope scope;
    scope.tenant_id = "default";
    scope.visible_only = true;

    const std::vector<float> q{1.0f, 0.0f, 0.0f, 0.0f};
    const auto sq = sqlite_idx.search_topk(conn, q, 10, scope);
    const auto zv = zvec_idx.search_topk(conn, q, 10, scope);

    // parity:都返回 {s1,s2}(s3 volatile 被 scope 精过滤),集合一致。
    EXPECT_EQ(id_set(sq), id_set(zv));
    EXPECT_EQ(id_set(zv), (std::set<std::string>{"s1", "s2"}));
    // s1(=query)最相似,两后端 top1 都是 s1。
    ASSERT_FALSE(sq.empty());
    ASSERT_FALSE(zv.empty());
    EXPECT_EQ(sq.front().stmt_id, "s1");
    EXPECT_EQ(zv.front().stmt_id, "s1");

    zvp.reset();  // 先析构(flush rocksdb)再删目录,避免 flush-after-delete 噪音
    std::filesystem::remove_all(coll);
}

// holder scope parity:别的 holder 的向量被过滤。
TEST(ZvecVectorIndex, ParityScopeHolderFilter) {
    auto a = make_adapter();
    auto& conn = a->connection();
    seed_stmt(conn, "mine", "cog-self", "consolidated");
    seed_stmt(conn, "other", "cog-bob", "consolidated");

    SqliteBlobVectorIndex sqlite_idx;
    const std::string coll = temp_coll("holder");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    auto& zvec_idx = *zvp;

    const std::vector<float> v{1.0f, 0.0f, 0.0f, 0.0f};
    for (VectorIndex* idx : {static_cast<VectorIndex*>(&sqlite_idx),
                             static_cast<VectorIndex*>(&zvec_idx)}) {
        idx->insert(conn, "mine", "default", v);
        idx->insert(conn, "other", "default", v);
    }

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "cog-self";
    scope.visible_only = true;

    const auto sq = sqlite_idx.search_topk(conn, v, 10, scope);
    const auto zv = zvec_idx.search_topk(conn, v, 10, scope);
    EXPECT_EQ(id_set(sq), id_set(zv));
    EXPECT_EQ(id_set(zv), (std::set<std::string>{"mine"}));  // 仅自己 holder

    zvp.reset();  // 先析构(flush rocksdb)再删目录,避免 flush-after-delete 噪音
    std::filesystem::remove_all(coll);
}

// include_volatile parity:默认不见 volatile,放宽后见;pending_review 的
// volatile 行与别的 holder 的 volatile 行两种都不见(只放宽巩固状态)。
// holder 与 include_volatile 两个绑定都在场,钉住 zvec 精过滤 SQL 的位置参数顺序。
TEST(ZvecVectorIndex, ParityIncludeVolatileWidensOnlyConsolidationState) {
    auto a = make_adapter();
    auto& conn = a->connection();
    seed_stmt(conn, "con", "cog-self", "consolidated");
    seed_stmt(conn, "vol", "cog-self", "volatile");
    seed_stmt(conn, "vol_pending", "cog-self", "volatile", "pending_review");
    seed_stmt(conn, "vol_other", "cog-bob", "volatile");

    SqliteBlobVectorIndex sqlite_idx;
    const std::string coll = temp_coll("include_volatile");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    auto& zvec_idx = *zvp;

    const std::vector<float> v{1.0f, 0.0f, 0.0f, 0.0f};
    for (VectorIndex* idx : {static_cast<VectorIndex*>(&sqlite_idx),
                             static_cast<VectorIndex*>(&zvec_idx)}) {
        for (const char* id : {"con", "vol", "vol_pending", "vol_other"})
            idx->insert(conn, id, "default", v);
    }

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "cog-self";
    scope.visible_only = true;
    EXPECT_FALSE(scope.include_volatile);  // 默认关

    auto sq = sqlite_idx.search_topk(conn, v, 10, scope);
    auto zv = zvec_idx.search_topk(conn, v, 10, scope);
    EXPECT_EQ(id_set(sq), id_set(zv));
    EXPECT_EQ(id_set(zv), (std::set<std::string>{"con"}));

    scope.include_volatile = true;
    sq = sqlite_idx.search_topk(conn, v, 10, scope);
    zv = zvec_idx.search_topk(conn, v, 10, scope);
    EXPECT_EQ(id_set(sq), id_set(zv));
    EXPECT_EQ(id_set(zv), (std::set<std::string>{"con", "vol"}));

    zvp.reset();  // 先析构(flush rocksdb)再删目录,避免 flush-after-delete 噪音
    std::filesystem::remove_all(coll);
}

// remove parity:删除后两后端都查不到。
TEST(ZvecVectorIndex, ParityRemove) {
    auto a = make_adapter();
    auto& conn = a->connection();
    seed_stmt(conn, "x", "cog-self", "consolidated");

    SqliteBlobVectorIndex sqlite_idx;
    const std::string coll = temp_coll("remove");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    auto& zvec_idx = *zvp;

    const std::vector<float> v{1.0f, 0.0f, 0.0f, 0.0f};
    sqlite_idx.insert(conn, "x", "default", v);
    zvec_idx.insert(conn, "x", "default", v);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.visible_only = true;
    EXPECT_EQ(zvec_idx.search_topk(conn, v, 10, scope).size(), 1u);

    sqlite_idx.remove(conn, "x", "default");
    zvec_idx.remove(conn, "x", "default");
    EXPECT_TRUE(sqlite_idx.search_topk(conn, v, 10, scope).empty());
    EXPECT_TRUE(zvec_idx.search_topk(conn, v, 10, scope).empty());

    zvp.reset();  // 先析构(flush rocksdb)再删目录,避免 flush-after-delete 噪音
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, SharedStmtIdIsTenantScoped) {
    auto a = make_adapter();
    auto& conn = a->connection();
    seed_stmt(conn, "shared", "alice", "consolidated", "approved", "tenant-a");
    seed_stmt(conn, "shared", "bob", "consolidated", "approved", "tenant-b");

    const std::string coll = temp_coll("tenant_scope");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    auto& index = *zvp;
    const std::vector<float> va{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> vb{0.0f, 1.0f, 0.0f, 0.0f};
    index.insert(conn, "shared", "tenant-a", va);
    index.insert(conn, "shared", "tenant-b", vb);

    SearchScope scope_a;
    scope_a.tenant_id = "tenant-a";
    SearchScope scope_b;
    scope_b.tenant_id = "tenant-b";
    ASSERT_EQ(index.search_topk(conn, va, 10, scope_a).size(), 1u);
    ASSERT_EQ(index.search_topk(conn, vb, 10, scope_b).size(), 1u);

    index.remove(conn, "shared", "tenant-a");
    EXPECT_TRUE(index.search_topk(conn, va, 10, scope_a).empty());
    EXPECT_EQ(index.search_topk(conn, vb, 10, scope_b).size(), 1u);

    zvp.reset();
    std::filesystem::remove_all(coll);
}

// perf 基线(Task 5.4):zvec HNSW vs SqliteBlobVectorIndex 暴力 cosine 的召回一致性
// + topk 延迟对照。验证「召回不退」(zvec HNSW 近似召回 ≥ 阈值 vs 暴力 ground truth)。
TEST(ZvecVectorIndex, PerfRecallAndLatencyVsSqlite) {
    auto a = make_adapter();
    auto& conn = a->connection();
    constexpr int N = 300, DIM = 16, K = 10, Q = 30;

    std::mt19937 rng(42);  // 固定种子,确定性。
    std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    auto rand_vec = [&]() {
        std::vector<float> v(DIM);
        for (auto& x : v) x = dist(rng);
        return v;
    };

    const std::string coll = temp_coll("perf");
    std::filesystem::remove_all(coll);
    SqliteBlobVectorIndex sqlite_idx;
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, DIM);

    for (int i = 0; i < N; ++i) {
        const std::string id = "p" + std::to_string(i);
        seed_stmt(conn, id.c_str(), "cog-self", "consolidated");
        const auto v = rand_vec();
        sqlite_idx.insert(conn, id, "default", v);
        zvp->insert(conn, id, "default", v);
    }

    SearchScope scope;
    scope.tenant_id = "default";
    scope.visible_only = true;

    using clock = std::chrono::steady_clock;
    long overlap = 0, denom = 0;
    double sq_us = 0, zv_us = 0;
    for (int q = 0; q < Q; ++q) {
        const auto qv = rand_vec();
        const auto t0 = clock::now();
        const auto sr = sqlite_idx.search_topk(conn, qv, K, scope);
        const auto t1 = clock::now();
        const auto zr = zvp->search_topk(conn, qv, K, scope);
        const auto t2 = clock::now();
        sq_us += std::chrono::duration<double, std::micro>(t1 - t0).count();
        zv_us += std::chrono::duration<double, std::micro>(t2 - t1).count();

        // 召回:zvec top-K 命中 sqlite top-K(暴力 ground truth)的比例。
        std::set<std::string> truth;
        for (const auto& r : sr) truth.insert(r.stmt_id);
        for (const auto& r : zr)
            if (truth.count(r.stmt_id)) ++overlap;
        denom += static_cast<long>(sr.size());
    }
    const double recall = denom ? static_cast<double>(overlap) / denom : 1.0;
    std::printf("[zvec perf] N=%d DIM=%d K=%d Q=%d | recall(zvec vs sqlite)=%.3f | "
                "sqlite=%.1fus zvec=%.1fus per-query\n",
                N, DIM, K, Q, recall, sq_us / Q, zv_us / Q);

    // 召回不退:zvec HNSW 近似召回应高(小规模近精确)。门设 0.7 留 HNSW 近似余量。
    EXPECT_GE(recall, 0.7);

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, OverFetchFindsEligibleBeyondCrowdedExcludedRows) {
    auto a = make_adapter();
    auto& conn = a->connection();
    SqliteBlobVectorIndex sqlite_idx;
    const std::string coll = temp_coll("crowded");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);

    const std::vector<float> exact{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> eligible{0.8f, 0.6f, 0.0f, 0.0f};
    // Insert 25 higher-scoring tom_inferred / statement-object rows (exceeds kOverFetch=4 at k=1).
    for (int i = 0; i < 25; ++i) {
        const std::string id = "tom-" + std::to_string(i);
        seed_stmt(conn, id.c_str(), "alice", "consolidated", "approved",
                  "default", "tom_inferred", "statement");
        sqlite_idx.insert(conn, id, "default", exact);
        zvp->insert(conn, id, "default", exact);
    }
    seed_stmt(conn, "real-hit", "alice", "consolidated");
    sqlite_idx.insert(conn, "real-hit", "default", eligible);
    zvp->insert(conn, "real-hit", "default", eligible);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    scope.exclude_tom_inferred = true;
    scope.exclude_statement_objects = true;

    const auto sq = sqlite_idx.search_topk(conn, exact, 1, scope);
    const auto zv = zvp->search_topk(conn, exact, 1, scope);
    ASSERT_EQ(sq.size(), 1u);
    ASSERT_EQ(zv.size(), 1u);
    EXPECT_EQ(sq[0].stmt_id, "real-hit");
    EXPECT_EQ(zv[0].stmt_id, "real-hit");

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, LowCapFallbackFindsValidRowBeyondCapAndSupportsRemove) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("cap_fallback");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    zvp->set_max_fetch_k_for_test(4);

    const std::vector<float> exact{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> eligible{0.7f, 0.7f, 0.0f, 0.0f};
    for (int i = 0; i < 10; ++i) {
        const std::string id = "tom-cap-" + std::to_string(i);
        seed_stmt(conn, id.c_str(), "alice", "consolidated", "approved",
                  "default", "tom_inferred", "statement");
        zvp->insert(conn, id, "default", exact);
    }
    seed_stmt(conn, "real-cap-hit", "alice", "consolidated");
    zvp->insert(conn, "real-cap-hit", "default", eligible);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    scope.exclude_tom_inferred = true;
    scope.exclude_statement_objects = true;

    const auto hits = zvp->search_topk(conn, exact, 1, scope);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].stmt_id, "real-cap-hit");

    zvp->remove(conn, "real-cap-hit", "default");
    EXPECT_TRUE(zvp->search_topk(conn, exact, 1, scope).empty());

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, LowCapFallbackUnionsStatementVectorsSuppressesTombstonesAndClearTenantCleansAll) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("union_clear");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    zvp->set_max_fetch_k_for_test(4);

    const std::vector<float> exact{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> sv_vec{0.9f, 0.1f, 0.0f, 0.0f};
    const std::vector<float> zv_vec{0.6f, 0.8f, 0.0f, 0.0f};
    for (int i = 0; i < 6; ++i) {
        const std::string id = "tom-u-" + std::to_string(i);
        seed_stmt(conn, id.c_str(), "alice", "consolidated", "approved",
                  "default", "tom_inferred", "statement");
        zvp->insert(conn, id, "default", exact);
    }

    // Legacy row only in statement_vectors (with non-zero score) + removed tombstone row also in statement_vectors.
    SqliteBlobVectorIndex blob_idx;
    seed_stmt(conn, "sv-legacy", "alice", "consolidated");
    blob_idx.insert(conn, "sv-legacy", "default", sv_vec);

    seed_stmt(conn, "sv-tombstoned", "alice", "consolidated");
    blob_idx.insert(conn, "sv-tombstoned", "default", exact);
    zvp->insert(conn, "sv-tombstoned", "default", exact);
    zvp->remove(conn, "sv-tombstoned", "default");

    seed_stmt(conn, "zv-only", "alice", "consolidated");
    zvp->insert(conn, "zv-only", "default", zv_vec);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    scope.exclude_tom_inferred = true;
    scope.exclude_statement_objects = true;

    const auto hits = zvp->search_topk(conn, exact, 5, scope);
    const auto ids = id_set(hits);
    EXPECT_TRUE(ids.contains("sv-legacy"));
    EXPECT_TRUE(ids.contains("zv-only"));
    EXPECT_FALSE(ids.contains("sv-tombstoned")) << "deleted=1 tombstone must suppress statement_vectors fallback";

    // clear_tenant removes UNION of statement_vectors + zvec_vectors and leaves ZERO rows (including tombstones!) in zvec_vectors.
    const auto outcome = memoryops::clear_tenant(*a, "default", zvp.get());
    EXPECT_GE(outcome.vectors_removed, 7);
    sqlite3_stmt* cnt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
        conn.raw(), "SELECT COUNT(*) FROM zvec_vectors WHERE tenant_id='default'", -1, &cnt, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(cnt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(cnt, 0), 0);
    sqlite3_finalize(cnt);
    EXPECT_TRUE(zvp->search_topk(conn, exact, 5, scope).empty());

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, ExternalOnlyVectorsFoundBeyondCapAndClearedByClearTenant) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("external_only");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);
    zvp->set_max_fetch_k_for_test(4);

    const std::vector<float> exact{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> eligible{0.6f, 0.8f, 0.0f, 0.0f};
    for (int i = 0; i < 6; ++i) {
        const std::string id = "tom-ext-" + std::to_string(i);
        seed_stmt(conn, id.c_str(), "alice", "consolidated", "approved",
                  "default", "tom_inferred", "statement");
        zvp->insert(conn, id, "default", exact);
    }

    seed_stmt(conn, "ext-only-hit", "alice", "consolidated");
    zvp->insert(conn, "ext-only-hit", "default", eligible);
    // Simulate external-only zvec entry (e.g. pre-0042 zvec store) by dropping SQL mirror row.
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "DELETE FROM zvec_vectors WHERE tenant_id='default' AND stmt_id='ext-only-hit'",
        nullptr, nullptr, nullptr), SQLITE_OK);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    scope.exclude_tom_inferred = true;
    scope.exclude_statement_objects = true;

    const auto hits = zvp->search_topk(conn, exact, 2, scope);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].stmt_id, "ext-only-hit");

    // clear_tenant purges even the external-only vector missing from zvec_vectors/statement_vectors.
    const auto outcome = memoryops::clear_tenant(*a, "default", zvp.get());
    EXPECT_GE(outcome.vectors_removed, 7);

    // Re-seeding the SQL statement row alone must NOT resurrect the deleted external vector.
    seed_stmt(conn, "ext-only-hit", "alice", "consolidated");
    zvp->set_max_fetch_k_for_test(64);
    EXPECT_TRUE(zvp->search_topk(conn, exact, 2, scope).empty());

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, NormalAndFallbackReturnCosineSimilarityAndSuppressExternalTombstones) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("cosine_sim_tomb");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);

    const std::vector<float> q{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> mid{0.8f, 0.6f, 0.0f, 0.0f};
    const std::vector<float> orth{0.0f, 1.0f, 0.0f, 0.0f};

    // 1. P2 #13: Normal search returns cosine similarity (~1.0 exact, ~0.0 orthogonal), NOT cosine distance.
    seed_stmt(conn, "norm-exact", "alice", "consolidated");
    seed_stmt(conn, "norm-orth", "alice", "consolidated");
    seed_stmt(conn, "tomb-ext", "alice", "consolidated");
    zvp->insert(conn, "norm-exact", "default", q);
    zvp->insert(conn, "norm-orth", "default", orth);
    zvp->insert(conn, "tomb-ext", "default", q);

    // P2 #14: SQL tombstone in zvec_vectors suppresses external zvec hit in NORMAL search_topk.
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "UPDATE zvec_vectors SET deleted=1 WHERE tenant_id='default' AND stmt_id='tomb-ext'",
        nullptr, nullptr, nullptr), SQLITE_OK);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    const auto norm_hits = zvp->search_topk(conn, q, 10, scope);
    ASSERT_EQ(norm_hits.size(), 2u);
    EXPECT_EQ(norm_hits[0].stmt_id, "norm-exact");
    EXPECT_GT(norm_hits[0].score, 0.99);
    EXPECT_EQ(norm_hits[1].stmt_id, "norm-orth");
    EXPECT_LT(std::abs(norm_hits[1].score), 0.01);

    // 2. P2 #13: Fallback merge converts external zvec cosine distance to similarity before sorting
    //    together with SQL statement_vectors cosine scores (1.0 ext > 0.8 sql > 0.0 ext).
    zvp->set_max_fetch_k_for_test(4);
    for (int i = 0; i < 6; ++i) {
        const std::string id = "tom-sim-" + std::to_string(i);
        seed_stmt(conn, id.c_str(), "bob", "consolidated", "approved",
                  "default", "tom_inferred", "statement");
        zvp->insert(conn, id, "default", q);
    }
    SqliteBlobVectorIndex blob_idx;
    seed_stmt(conn, "sql-mid", "bob", "consolidated");
    blob_idx.insert(conn, "sql-mid", "default", mid);

    seed_stmt(conn, "ext-best", "bob", "consolidated");
    zvp->insert(conn, "ext-best", "default", q);
    seed_stmt(conn, "ext-worst", "bob", "consolidated");
    zvp->insert(conn, "ext-worst", "default", orth);
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "DELETE FROM zvec_vectors WHERE tenant_id='default' AND stmt_id IN ('ext-best','ext-worst')",
        nullptr, nullptr, nullptr), SQLITE_OK);

    SearchScope bob_scope;
    bob_scope.tenant_id = "default";
    bob_scope.holder_id = "bob";
    bob_scope.visible_only = true;
    bob_scope.exclude_tom_inferred = true;
    bob_scope.exclude_statement_objects = true;
    const auto fb_hits = zvp->search_topk(conn, q, 3, bob_scope);
    ASSERT_EQ(fb_hits.size(), 3u);
    EXPECT_EQ(fb_hits[0].stmt_id, "ext-best");
    EXPECT_GT(fb_hits[0].score, 0.99);
    EXPECT_EQ(fb_hits[1].stmt_id, "sql-mid");
    EXPECT_NEAR(fb_hits[1].score, 0.8, 0.01);
    EXPECT_EQ(fb_hits[2].stmt_id, "ext-worst");
    EXPECT_LT(std::abs(fb_hits[2].score), 0.01);

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, SearchTopKMaxIntAvoidsOverflowAndClearTenantExternalHonorsSkipIds) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("maxint_skip");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);

    const std::vector<float> q{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> mid{0.8f, 0.6f, 0.0f, 0.0f};
    seed_stmt(conn, "s-keep", "alice", "consolidated");
    seed_stmt(conn, "s-clear", "alice", "consolidated");
    zvp->insert(conn, "s-keep", "default", q);
    zvp->insert(conn, "s-clear", "default", mid);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    // Additional P3: k = INT_MAX must not overflow or over-reserve memory.
    const auto all_hits = zvp->search_topk(conn, q, std::numeric_limits<int>::max(), scope);
    EXPECT_EQ(id_set(all_hits), (std::set<std::string>{"s-keep", "s-clear"}));

    // Drop SQL mirror rows to simulate external-only entries and skip s-keep during clear.
    ASSERT_EQ(sqlite3_exec(
        conn.raw(), "DELETE FROM zvec_vectors WHERE tenant_id='default'", nullptr, nullptr, nullptr),
        SQLITE_OK);
    std::size_t ext_failed = 0;
    const std::unordered_set<std::string> skip_ids{"s-keep"};
    const std::size_t removed = zvp->clear_tenant_external("default", &ext_failed, &skip_ids);
    EXPECT_EQ(removed, 1u);
    EXPECT_EQ(ext_failed, 0u);

    const auto after_hits = zvp->search_topk(conn, q, 10, scope);
    EXPECT_EQ(id_set(after_hits), (std::set<std::string>{"s-keep"}));

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, ReinsertUpdatesVectorAndAbortsBeforeMutationOnDimError) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("reinsert_order");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);

    const std::vector<float> v1{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> v2{0.0f, 1.0f, 0.0f, 0.0f};
    const std::vector<float> bad_dim{1.0f, 0.0f};

    seed_stmt(conn, "s-re", "alice", "consolidated");
    zvp->insert(conn, "s-re", "default", v1);
    EXPECT_THROW(zvp->insert(conn, "s-re", "default", bad_dim), std::runtime_error);

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    auto hits = zvp->search_topk(conn, v1, 5, scope);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].stmt_id, "s-re");
    EXPECT_GT(hits[0].score, 0.99);

    zvp->insert(conn, "s-re", "default", v2);
    hits = zvp->search_topk(conn, v2, 5, scope);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].stmt_id, "s-re");
    EXPECT_GT(hits[0].score, 0.99);

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, HashedPkForLongColonIdsAndOuterRollbackRestore) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("hashed_pk_and_rollback");
    std::filesystem::remove_all(coll);
    auto zvp = std::make_unique<ZvecVectorIndex>(coll, 4);

    const std::string colon_tenant = "tenant:alpha:01";
    const std::string long_sid =
        "stmt:with:colons:and:length:exceeding:sixty_four_characters_0123456789abcdef";
    seed_stmt(conn, long_sid.c_str(), "alice", "consolidated", "approved", colon_tenant.c_str());

    const std::vector<float> v1{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> v2{0.0f, 1.0f, 0.0f, 0.0f};
    zvp->insert(conn, long_sid, colon_tenant, v1);

    SearchScope scope;
    scope.tenant_id = colon_tenant;
    scope.holder_id = "alice";
    scope.visible_only = true;
    auto hits = zvp->search_topk(conn, v1, 5, scope);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].stmt_id, long_sid);
    EXPECT_GT(hits[0].score, 0.99);

    // Outer SQLite rollback must restore the prior vector in zvec as well as SQLite.
    conn.exec("BEGIN IMMEDIATE");
    zvp->insert(conn, long_sid, colon_tenant, v2);
    conn.exec("ROLLBACK");

    hits = zvp->search_topk(conn, v1, 5, scope);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].stmt_id, long_sid);
    EXPECT_GT(hits[0].score, 0.99);
    hits = zvp->search_topk(conn, v2, 5, scope);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_LT(std::abs(hits[0].score), 0.01);

    zvp->remove(conn, long_sid, colon_tenant);
    EXPECT_TRUE(zvp->search_topk(conn, v1, 5, scope).empty());

    zvp.reset();
    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, SavepointRollbackEncodedLiteralCoexistAndOwnerHooksPreserved) {
    auto a = make_adapter();
    auto& conn = a->connection();
    const std::string coll = temp_coll("savepoint_and_hooks");
    std::filesystem::remove_all(coll);

    const std::vector<float> v1{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> v2{0.0f, 1.0f, 0.0f, 0.0f};
    const std::string lit_encoded = detail::encode_zvec_primary_key("default", "s1");
    seed_stmt(conn, "s1", "alice", "consolidated");
    seed_stmt(conn, lit_encoded.c_str(), "alice", "consolidated");
    seed_stmt(conn, "sp-rolled", "alice", "consolidated");

    int commits = 0;
    int rollbacks = 0;
    sqlite3_commit_hook(conn.raw(), [](void* p) { ++*static_cast<int*>(p); return 0; }, &commits);
    sqlite3_rollback_hook(conn.raw(), [](void* p) { ++*static_cast<int*>(p); }, &rollbacks);

    {
        ZvecVectorIndex idx(coll, 4);
        // Encoded key for s1 and literal ID equal to that encoded key must coexist.
        idx.insert(conn, "s1", "default", v1);
        idx.insert(conn, lit_encoded, "default", v2);

        // Savepoint rollback inside outer transaction must not leak across reopen and
        // must not overwrite caller's SQLite commit/rollback hooks.
        conn.exec("BEGIN IMMEDIATE");
        conn.exec("SAVEPOINT sp1");
        idx.insert(conn, "sp-rolled", "default", v1);
        conn.exec("ROLLBACK TO sp1");
        conn.exec("RELEASE sp1");
        conn.exec("COMMIT");

        conn.exec("BEGIN IMMEDIATE");
        conn.exec("ROLLBACK");
    }

    sqlite3_commit_hook(conn.raw(), nullptr, nullptr);
    sqlite3_rollback_hook(conn.raw(), nullptr, nullptr);
    EXPECT_GE(commits, 3);
    EXPECT_GE(rollbacks, 1);

    ZvecVectorIndex reopened(coll, 4);
    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;
    const auto hits = reopened.search_topk(conn, v1, 10, scope);
    EXPECT_EQ(id_set(hits), (std::set<std::string>{"s1", lit_encoded}));

    std::filesystem::remove_all(coll);
}

TEST(ZvecVectorIndex, MirrorAbsentSavepointRollbackAndSecondConnectionIsolation) {
    // Round 12 P2 #1 & #2: A mirrorless external vector must survive rolled-back outer-tx
    // savepoint inserts and removals, and an uncommitted outer-tx write on conn1 must never
    // hide committed data from a second connection conn2.
    const std::string coll = temp_coll("r12_isolation");
    const std::string db_path = coll + ".sqlite";
    std::filesystem::remove_all(coll);
    std::filesystem::remove(db_path);

    auto a1 = persistence::SqliteAdapter::open(db_path);
    persistence::MigrationRunner(a1->connection().raw()).migrate_to_latest();
    auto a2 = persistence::SqliteAdapter::open(db_path);
    auto& conn1 = a1->connection();
    auto& conn2 = a2->connection();

    const std::vector<float> v1{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> v2{0.0f, 1.0f, 0.0f, 0.0f};
    seed_stmt(conn1, "s1", "alice", "consolidated");

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;

    {
        ZvecVectorIndex idx(coll, 4);
        idx.insert(conn1, "s1", "default", v1);
        // Simulate external-only legacy vector (present in zvec, absent in SQLite zvec_vectors).
        ASSERT_EQ(sqlite3_exec(conn1.raw(),
                               "DELETE FROM zvec_vectors WHERE tenant_id='default' AND stmt_id='s1'",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);

        // Savepoint-rolled-back insert: conn2 sees v1 throughout, and v1 survives after COMMIT + reopen.
        conn1.exec("BEGIN IMMEDIATE");
        conn1.exec("SAVEPOINT sp_ins");
        idx.insert(conn1, "s1", "default", v2);
        const auto r_while_ins = idx.search_topk(conn2, v1, 5, scope);
        ASSERT_EQ(r_while_ins.size(), 1u);
        EXPECT_GT(r_while_ins[0].score, 0.99);
        conn1.exec("ROLLBACK TO sp_ins");
        conn1.exec("RELEASE sp_ins");
        conn1.exec("COMMIT");

        const auto after_ins_rb = idx.search_topk(conn1, v1, 5, scope);
        ASSERT_EQ(after_ins_rb.size(), 1u);
        EXPECT_GT(after_ins_rb[0].score, 0.99);

        // Savepoint-rolled-back remove: conn2 sees v1 throughout, and v1 survives after COMMIT + reopen.
        conn1.exec("BEGIN IMMEDIATE");
        conn1.exec("SAVEPOINT sp_rm");
        idx.remove(conn1, "s1", "default");
        const auto r_while_rm = idx.search_topk(conn2, v1, 5, scope);
        ASSERT_EQ(r_while_rm.size(), 1u);
        EXPECT_GT(r_while_rm[0].score, 0.99);
        conn1.exec("ROLLBACK TO sp_rm");
        conn1.exec("RELEASE sp_rm");
        conn1.exec("COMMIT");

        const auto after_rm_rb = idx.search_topk(conn1, v1, 5, scope);
        ASSERT_EQ(after_rm_rb.size(), 1u);
        EXPECT_GT(after_rm_rb[0].score, 0.99);
    }

    ZvecVectorIndex reopened(coll, 4);
    const auto after_reopen = reopened.search_topk(conn2, v1, 5, scope);
    ASSERT_EQ(after_reopen.size(), 1u);
    EXPECT_EQ(after_reopen[0].stmt_id, "s1");
    EXPECT_GT(after_reopen[0].score, 0.99);

    a2->close();
    a1->close();
    std::filesystem::remove_all(coll);
    std::filesystem::remove(db_path);
}

TEST(ZvecVectorIndex, CommittedOuterTxReconcilesThroughSecondConnectionAfterWriterCloses) {
    // Round 13 P2 #4: After conn1 commits an outer-tx replacement and closes without
    // reconciling, conn2 must reconcile the committed write and delete the pending sidecar.
    const std::string coll = temp_coll("r13_handoff");
    const std::string db_path = coll + ".sqlite";
    std::filesystem::remove_all(coll);
    std::filesystem::remove(db_path);

    auto a1 = persistence::SqliteAdapter::open(db_path);
    persistence::MigrationRunner(a1->connection().raw()).migrate_to_latest();
    auto a2 = persistence::SqliteAdapter::open(db_path);
    auto& conn1 = a1->connection();
    auto& conn2 = a2->connection();

    const std::vector<float> v1{1.0f, 0.0f, 0.0f, 0.0f};
    const std::vector<float> v2{0.0f, 1.0f, 0.0f, 0.0f};
    seed_stmt(conn1, "s1", "alice", "consolidated");

    SearchScope scope;
    scope.tenant_id = "default";
    scope.holder_id = "alice";
    scope.visible_only = true;

    {
        ZvecVectorIndex idx(coll, 4);
        idx.insert(conn1, "s1", "default", v1);
        conn1.exec("BEGIN IMMEDIATE");
        idx.insert(conn1, "s1", "default", v2);
        // While conn1 is uncommitted, conn2 still sees v1 (score ~1.0 on v1, ~0.0 on v2).
        const auto r_uncommitted = idx.search_topk(conn2, v1, 5, scope);
        ASSERT_EQ(r_uncommitted.size(), 1u);
        EXPECT_GT(r_uncommitted[0].score, 0.99);
        conn1.exec("COMMIT");
        a1->close();

        // Now conn1 is closed; conn2 search reconciles and removes the pending sidecar.
        const auto r_committed = idx.search_topk(conn2, v2, 5, scope);
        ASSERT_EQ(r_committed.size(), 1u);
        EXPECT_GT(r_committed[0].score, 0.99);
        EXPECT_FALSE(std::filesystem::exists(
            std::filesystem::path(coll) / ".starling_pending_sync"));
    }

    ZvecVectorIndex reopened(coll, 4);
    const auto r_reopen = reopened.search_topk(conn2, v2, 5, scope);
    ASSERT_EQ(r_reopen.size(), 1u);
    EXPECT_GT(r_reopen[0].score, 0.99);

    a2->close();
    std::filesystem::remove_all(coll);
    std::filesystem::remove(db_path);
}

}  // namespace starling::vector
