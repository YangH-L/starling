// test_memory_digest.cpp — digest 与 content_ids 的规范化。行直接插进三张表,不经
// 写侧:摘要要钉的是「同内容不同 UUID 得同一个摘要、排除清单的列不改摘要、指不到的
// 引用收敛成 missing」,这些用裸 INSERT 表达最直接,零 LLM、零网络。

#include "starling/memory/memory_digest.hpp"

#include "starling/crypto/sha256.hpp"
#include "starling/embedding/embedding_adapter.hpp"
#include "starling/embedding/embedding_worker.hpp"
#include "starling/extractor/fake_llm_adapter.hpp"
#include "starling/memory/memory_events.hpp"
#include "starling/memory/memory_ops.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/retrieval/source_retriever.hpp"
#include "starling/vector/source_vector_index.hpp"
#include "starling/vector/vector_index.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace starling::memoryops {

namespace {

constexpr std::string_view kTenant = "default";

std::unique_ptr<persistence::SqliteAdapter> make_adapter() {
    auto a = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(a->connection().raw()).migrate_to_latest();
    return a;
}

// 一个 engram:content_hash 决定它被引用成什么,id 两个库之间不同。
void insert_engram(persistence::Connection& conn, std::string_view id,
                   std::string_view content_hash) {
    persistence::Stmt s(conn.raw(),
        "INSERT INTO engrams(id,tenant_id,content_hash,source_kind,ingest_policy,"
        "ingest_mode,privacy_class,retention_mode,created_at) "
        "VALUES(?1,?2,?3,'user_input','store','whole_record','internal','audit_retain',"
        "'2026-01-01T00:00:00Z')");
    s.bind(id, kTenant, content_hash);
    s.step_done();
}

struct StatementSpec {
    std::string id;
    std::string object_value   = "auth";
    std::string engram_id      = "";    // evidence_json / source_spans_json 指向它
    std::string supersedes_id  = "";    // 空 → NULL
    std::string history_ts     = "";    // 非空 → confidence_history_json 带一项墙钟
    std::string review_status  = "approved";
};

void insert_statement(persistence::Connection& conn, const StatementSpec& spec) {
    const std::string evidence =
        spec.engram_id.empty()
            ? "[]"
            : R"([{"engram_ref":")" + spec.engram_id + R"(","status":"active"}])";
    const std::string spans =
        spec.engram_id.empty()
            ? "[]"
            : R"([{"engram_ref":")" + spec.engram_id + R"(","chunk_index":0}])";
    const std::string history =
        spec.history_ts.empty()
            ? "[]"
            : R"([{"old_value":0.7,"ts":")" + spec.history_ts + R"(","path":"mild"}])";
    persistence::Stmt s(conn.raw(),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,modality,"
        "polarity,confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,confidence_history_json,evidence_json,source_spans_json,"
        "supersedes_id,review_status,created_at,updated_at) "
        "VALUES(?1,?2,'alice','first_person','entity','cog-bob','responsible_for','str',"
        "?3,'h-obj','believes','pos',0.7,'2026-01-01T00:00:00Z',0.5,'{}',0.0,"
        "'2026-10-28T00:00:00Z','user_input',?4,?5,?6,?7,?8,'2026-10-28T00:00:00Z',"
        "'2026-10-28T00:00:00Z')");
    s.bind(spec.id, kTenant, spec.object_value, history, evidence, spans);
    if (spec.supersedes_id.empty()) {
        sqlite3_bind_null(s.raw(), 7);
    } else {
        persistence::detail::bind_sv(s.raw(), 7, spec.supersedes_id);
    }
    persistence::detail::bind_sv(s.raw(), 8, spec.review_status);
    s.step_done();
}

void insert_vector(persistence::Connection& conn, std::string_view stmt_id) {
    persistence::Stmt s(conn.raw(),
        "INSERT INTO statement_vectors(stmt_id,tenant_id,index_vector,raw_embedding,dim,"
        "model,status,retry_count,last_attempt_at,embedded_at) "
        "VALUES(?1,?2,x'0102',x'0102',8,'stub','embedded',0,NULL,"
        "'2026-10-28T00:00:00Z')");
    s.bind(stmt_id, kTenant);
    s.step_done();
}

void insert_event(persistence::Connection& conn, std::string_view key, std::int64_t seq,
                  std::string_view state, std::string_view engram_id,
                  const std::string& statement_ids_json, std::string_view text = "bob:hi") {
    persistence::Stmt s(conn.raw(),
        "INSERT INTO events(tenant_id,key,text,interlocutor,text_sha256,engram_ref,"
        "statement_ids_json,seq,state,failure_category) "
        "VALUES(?1,?2,?3,'bob','h',?4,?5,?6,?7,'')");
    s.bind(kTenant, key, text, engram_id, statement_ids_json, seq, state);
    s.step_done();
}

void exec(persistence::Connection& conn, const char* sql) {
    persistence::Stmt s(conn.raw(), sql);
    s.step_done();
}

}  // namespace

// 空库的摘要是三张空表的固定串。Python 侧的 EMPTY 常量就是这一个值,门面与核心层
// 对不上时这条先红。
TEST(MemoryDigest, EmptyLibraryIsTheFixedThreeTableDigest) {
    auto a = make_adapter();
    const std::string expected =
        crypto::sha256_hex(R"({"events":[],"statement_vectors":[],"statements":[]})");
    EXPECT_EQ(digest(a->connection(), kTenant), expected);
    // 另一个空库给同一个值(摘要里没有任何与这次打开有关的东西)。
    auto b = make_adapter();
    EXPECT_EQ(digest(b->connection(), kTenant), expected);
}

// 排除清单的列:自增计数、墙钟、批次 id 改了,摘要不动。
TEST(MemoryDigest, ExcludedColumnsDoNotChangeTheDigest) {
    auto a = make_adapter();
    auto& conn = a->connection();
    insert_engram(conn, "eng-1", "hash-1");
    insert_statement(conn, {.id = "s-1", .engram_id = "eng-1"});
    insert_vector(conn, "s-1");
    insert_event(conn, "e#0", 0, "committed", "eng-1", R"(["s-1"])");
    const std::string before = digest(conn, kTenant);

    exec(conn, "UPDATE statements SET access_count=7, last_accessed='2030-01-01T00:00:00Z',"
               " created_at='2030-01-01T00:00:00Z', updated_at='2030-01-01T00:00:00Z',"
               " replay_count=3, last_replayed='2030-01-01T00:00:00Z',"
               " last_replay_batch_id='batch-x', inferred_at='2030-01-01T00:00:00Z'");
    exec(conn, "UPDATE statement_vectors SET retry_count=9,"
               " last_attempt_at='2030-01-01T00:00:00Z', embedded_at='2030-01-01T00:00:00Z'");
    EXPECT_EQ(digest(conn, kTenant), before);

    // 对照:不在清单里的列一改,摘要必须变(否则上面那条是因为什么都没算才相等)。
    exec(conn, "UPDATE statements SET activation=0.9");
    EXPECT_NE(digest(conn, kTenant), before);
}

// 同内容、不同 UUID(行 id、engram id、引用它们的 JSON 与事件列全都不同)→ 同一个摘要。
TEST(MemoryDigest, SameContentWithDifferentUuidsGivesTheSameDigest) {
    auto a = make_adapter();
    auto b = make_adapter();
    insert_engram(a->connection(), "eng-a", "hash-1");
    insert_statement(a->connection(), {.id = "s-a", .engram_id = "eng-a"});
    insert_vector(a->connection(), "s-a");
    insert_event(a->connection(), "e#0", 0, "committed", "eng-a", R"(["s-a"])");

    insert_engram(b->connection(), "eng-b", "hash-1");
    insert_statement(b->connection(), {.id = "s-b", .engram_id = "eng-b"});
    insert_vector(b->connection(), "s-b");
    insert_event(b->connection(), "e#0", 0, "committed", "eng-b", R"(["s-b"])");

    EXPECT_EQ(digest(a->connection(), kTenant), digest(b->connection(), kTenant));
    // 内容真变了就必须不同。
    exec(b->connection(), "UPDATE statements SET object_value='billing'");
    EXPECT_NE(digest(a->connection(), kTenant), digest(b->connection(), kTenant));
}

// 指不到的引用:两个库各指向一个不存在的不同 UUID,都收敛成 missing。
// supersedes_id、derived_from_json、events.engram_ref、events.statement_ids_json
// 四处引用各测一遍。
TEST(MemoryDigest, DanglingReferencesCollapseToMissing) {
    auto a = make_adapter();
    auto b = make_adapter();
    insert_statement(a->connection(), {.id = "s-a", .supersedes_id = "gone-a"});
    insert_statement(b->connection(), {.id = "s-b", .supersedes_id = "gone-b"});
    exec(a->connection(), R"(UPDATE statements SET derived_from_json='["gone-a2"]')");
    exec(b->connection(), R"(UPDATE statements SET derived_from_json='["gone-b2"]')");
    insert_event(a->connection(), "e#0", 0, "committed", "gone-a3", R"(["gone-a4"])");
    insert_event(b->connection(), "e#0", 0, "committed", "gone-b3", R"(["gone-b4"])");
    EXPECT_EQ(digest(a->connection(), kTenant), digest(b->connection(), kTenant));

    // missing 不是「什么都不算」:真指到一行时摘要与指不到时不同。
    insert_statement(a->connection(), {.id = "s-a0", .object_value = "old"});
    insert_statement(b->connection(), {.id = "s-b0", .object_value = "old"});
    exec(a->connection(), "UPDATE statements SET supersedes_id='s-a0' WHERE id='s-a'");
    const std::string a_pointing = digest(a->connection(), kTenant);
    EXPECT_NE(a_pointing, digest(b->connection(), kTenant));
    exec(b->connection(), "UPDATE statements SET supersedes_id='s-b0' WHERE id='s-b'");
    EXPECT_EQ(a_pointing, digest(b->connection(), kTenant));
}

// confidence_history_json 每项的墙钟 ts 要去掉(设计源的排除清单没写这一条)。
TEST(MemoryDigest, ConfidenceHistoryWallClockIsDropped) {
    auto a = make_adapter();
    auto b = make_adapter();
    insert_statement(a->connection(), {.id = "s-a", .history_ts = "2026-10-28T23:14:07Z"});
    insert_statement(b->connection(), {.id = "s-b", .history_ts = "2026-10-29T06:40:11Z"});
    EXPECT_EQ(digest(a->connection(), kTenant), digest(b->connection(), kTenant));

    // 同一项里别的字段仍然算:ts 之外没被连带去掉。
    exec(b->connection(),
         R"(UPDATE statements SET confidence_history_json='[{"old_value":0.2,"ts":"x","path":"mild"}]')");
    EXPECT_NE(digest(a->connection(), kTenant), digest(b->connection(), kTenant));
}

// state='abandoned' 的事件行只算 key 与 state:原文、seq 与失败原因不进摘要。
TEST(MemoryDigest, AbandonedEventCountsOnlyKeyAndState) {
    auto a = make_adapter();
    auto b = make_adapter();
    insert_event(a->connection(), "e#0", 0, "abandoned", "", "[]", "bob:one");
    insert_event(b->connection(), "e#0", 3, "abandoned", "", "[]", "bob:two");
    exec(a->connection(), "UPDATE events SET failure_category='timeout'");
    const std::string empty =
        crypto::sha256_hex(R"({"events":[],"statement_vectors":[],"statements":[]})");
    EXPECT_EQ(digest(a->connection(), kTenant), digest(b->connection(), kTenant));
    EXPECT_NE(digest(a->connection(), kTenant), empty);
    // key 变了就是另一件事:摘要必须变。
    exec(b->connection(), "UPDATE events SET key='e#9'");
    EXPECT_NE(digest(a->connection(), kTenant), digest(b->connection(), kTenant));
}

// 召回看不见的行照样进摘要:review_status 一改,摘要就变。
TEST(MemoryDigest, RowsInvisibleToRecallStillCount) {
    auto a = make_adapter();
    auto& conn = a->connection();
    insert_statement(conn, {.id = "s-1"});
    const std::string before = digest(conn, kTenant);
    exec(conn, "UPDATE statements SET review_status='pending_review'");
    EXPECT_NE(digest(conn, kTenant), before);
    exec(conn, "UPDATE statements SET consolidation_state='archived'");
    EXPECT_NE(digest(conn, kTenant), before);
}

// 另一个租户的行不进本租户的摘要。
TEST(MemoryDigest, OtherTenantRowsAreNotCounted) {
    auto a = make_adapter();
    auto& conn = a->connection();
    insert_statement(conn, {.id = "s-1"});
    const std::string before = digest(conn, kTenant);
    exec(conn, "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
               "subject_kind,subject_id,predicate,object_kind,object_value,"
               "canonical_object_hash,modality,polarity,confidence,observed_at,salience,"
               "affect_json,activation,last_accessed,provenance,created_at,updated_at) "
               "VALUES('s-2','other','alice','first_person','entity','cog-bob','p','str',"
               "'v','h','believes','pos',0.7,'2026-01-01T00:00:00Z',0.5,'{}',0.0,"
               "'2026-10-28T00:00:00Z','user_input','2026-10-28T00:00:00Z',"
               "'2026-10-28T00:00:00Z')");
    EXPECT_EQ(digest(conn, kTenant), before);
}

// content_ids:本租户的 id → 64 位十六进制;不认识的 id → missing;两个库里同内容
// 的行给同一个内容 id。
TEST(MemoryDigest, ContentIdsMapsKnownIdsAndMarksUnknownOnesMissing) {
    auto a = make_adapter();
    auto b = make_adapter();
    insert_engram(a->connection(), "eng-a", "hash-1");
    insert_engram(b->connection(), "eng-b", "hash-1");
    insert_statement(a->connection(), {.id = "s-a", .engram_id = "eng-a"});
    insert_statement(b->connection(), {.id = "s-b", .engram_id = "eng-b"});

    const auto got = content_ids(a->connection(), kTenant, {"s-a", "no-such-id", "s-a"});
    ASSERT_EQ(got.size(), 2U);                     // 重复 id 只出现一次
    EXPECT_EQ(got.at("no-such-id"), "missing");
    EXPECT_EQ(got.at("s-a").size(), 64U);
    EXPECT_EQ(got.at("s-a").find_first_not_of("0123456789abcdef"), std::string::npos);

    const auto other = content_ids(b->connection(), kTenant, {"s-b"});
    EXPECT_EQ(got.at("s-a"), other.at("s-b"));     // UUID 不同,内容 id 相同

    // 内容一变,内容 id 就变;引用列不进内容 id,所以改它不影响。
    exec(b->connection(), "UPDATE statements SET object_value='billing'");
    EXPECT_NE(got.at("s-a"), content_ids(b->connection(), kTenant, {"s-b"}).at("s-b"));
    exec(b->connection(), "UPDATE statements SET object_value='auth', supersedes_id='x',"
                          R"( derived_from_json='["y"]')");
    EXPECT_EQ(got.at("s-a"), content_ids(b->connection(), kTenant, {"s-b"}).at("s-b"));

    EXPECT_TRUE(content_ids(a->connection(), kTenant, {}).empty());
}

// 两行完全同内容(只有 id 不同)时的序:摘要不因插入顺序而变。
TEST(MemoryDigest, DuplicateContentRowsSortDeterministically) {
    auto a = make_adapter();
    auto b = make_adapter();
    insert_statement(a->connection(), {.id = "s-1"});
    insert_statement(a->connection(), {.id = "s-2"});
    insert_statement(b->connection(), {.id = "z-2"});   // 反序插入
    insert_statement(b->connection(), {.id = "z-1"});
    EXPECT_EQ(digest(a->connection(), kTenant), digest(b->connection(), kTenant));
}

namespace {

constexpr const char* kPerHolderClaims =
    R"JSON([{"holder":"alice","holder_perspective":"FIRST_PERSON","subject":"Bob","predicate":"responsible_for","object":"auth","modality":"BELIEVES","polarity":"POS","nesting_depth":0}])JSON";
constexpr const char* kEpoch = "2026-01-01T00:00:00Z";

nlohmann::json make_shared_turn(std::string_view speaker, std::string_view text,
                                std::string_view session_id, std::int64_t turn_index,
                                const std::vector<std::string>& audience,
                                std::string_view observed_at) {
    return {
        {"speaker", speaker},
        {"text", text},
        {"session_id", session_id},
        {"turn_index", turn_index},
        {"audience", audience},
        {"turn_id", nullptr},
        {"observed_at", observed_at},
        {"provenance", "source_time"},
    };
}

}  // namespace

// per_holder 模式: events.audience_json='' 且 BeliefTracker 写了 cognizer_presence_log,
// 左脑表为空时必须产出与旧版 3 键(无 audience_json 列、无左脑表)逐字节一致的摘要。
TEST(MemoryDigest, PerHolderWithPresenceLogUnchanged) {
    auto a = make_adapter();
    auto b = make_adapter();
    extractor::FakeLLMAdapter llm;
    llm.set_default_response(extractor::LLMResponse{.raw_xml = kPerHolderClaims, .ok = true});

    RememberParams params;
    params.tenant_id = std::string(kTenant);
    params.holder_id = "alice";
    params.interlocutor = "bob";
    params.adapter_name = "facade";
    params.source_prefix = "mem-";

    for (auto* adapter : {a.get(), b.get()}) {
        const auto res = remember_event(*adapter, llm, params, RememberPrompts{},
                                        "ev-ph-1", "bob: I handle auth", kEpoch);
        ASSERT_EQ(res.outcome, "accepted");
        embedding::StubEmbeddingAdapter emb(8);
        vector::SqliteBlobVectorIndex idx;
        embedding::EmbeddingWorker worker(*adapter, emb, idx);
        ASSERT_EQ(embed_pending(*adapter, worker, "2026-01-01T00:01:00Z").embedded, 1);
    }

    // BeliefTracker 已在 per_holder 模式下写入 cognizer_presence_log。
    {
        persistence::Stmt q(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log WHERE tenant_id=?1");
        q.bind(kTenant);
        ASSERT_TRUE(q.step_row());
        EXPECT_GE(sqlite3_column_int64(q.raw(), 0), 1);
    }

    // 把 b 还原成 0038/0040 历史形态(清掉 presence_log、去掉 0041 audience_json 与左脑表),
    // 验证 a 的摘要与历史 3 键格式逐字节相等。
    exec(b->connection(), "DELETE FROM cognizer_presence_log");
    exec(b->connection(), "DROP TABLE shared_source_events");
    exec(b->connection(), "DROP TABLE source_unit_vectors");
    exec(b->connection(), "DROP TABLE source_unit_meta");
    exec(b->connection(), "ALTER TABLE events DROP COLUMN audience_json");

    const std::string legacy_digest = digest(b->connection(), kTenant);
    EXPECT_EQ(digest(a->connection(), kTenant), legacy_digest);

    // 往 a 再插一条右脑在场行也不得触发左脑摘要。
    exec(a->connection(),
         "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel) "
         "VALUES('extra:eng','default','carol','right-only-engram','2026-01-01T00:02:00Z','default')");
    EXPECT_EQ(digest(a->connection(), kTenant), legacy_digest);

    // 对比: 一旦 events.audience_json 非空(例如 hybrid 模式写入), 摘要必须变化。
    exec(a->connection(), R"(UPDATE events SET audience_json='["alice","bob"]' WHERE key='ev-ph-1')");
    EXPECT_NE(digest(a->connection(), kTenant), legacy_digest);
}

// 左脑表非空时纳入 4 个左脑键, 感知全部左脑内容变更并排除墙钟/重试/行身份等簿记列。
TEST(MemoryDigest, SharedSourceSensitiveAndClockInvariant) {
    auto a = make_adapter();
    auto b = make_adapter();

    const auto turns = nlohmann::json::array({
        make_shared_turn("alice", "the lantern is lit", "scene-1", 0, {"alice", "bob"},
                         "2026-01-02T00:00:00Z"),
        make_shared_turn("bob", "meet by the fountain", "scene-1", 1, {"alice", "bob"},
                         "2026-01-02T00:01:00Z"),
    });

    const auto out_a = retain_shared_source_event(
        *a, kTenant, "shared-1", {"alice", "bob"}, turns.dump(), "", kEpoch);
    const auto out_b = retain_shared_source_event(
        *b, kTenant, "shared-1", {"alice", "bob"}, turns.dump(), "", kEpoch);
    ASSERT_EQ(out_a.outcome, "accepted");
    ASSERT_EQ(out_b.outcome, "accepted");
    ASSERT_NE(out_a.engram_refs, out_b.engram_refs);

    for (auto* adapter : {a.get(), b.get()}) {
        embedding::StubEmbeddingAdapter emb(8);
        vector::SqliteBlobVectorIndex stmt_idx;
        vector::SqliteSourceVectorIndex source_idx;
        embedding::EmbeddingWorker worker(*adapter, emb, stmt_idx, {}, &source_idx);
        ASSERT_EQ(worker.tick_one_batch(adapter->connection(), "2026-01-02T00:05:00Z").source_embedded, 2);
    }

    const std::string base_a = digest(a->connection(), kTenant);
    EXPECT_EQ(base_a, digest(b->connection(), kTenant));
    const std::string empty_three_key =
        crypto::sha256_hex(R"({"events":[],"statement_vectors":[],"statements":[]})");
    EXPECT_NE(base_a, empty_three_key);

    // 1. 墙钟/重试/行身份簿记列变更不得影响摘要。
    exec(b->connection(),
         "UPDATE source_unit_vectors SET last_attempt_at='2030-05-05T00:00:00Z',"
         " embedded_at='2031-06-06T00:00:00Z', retry_count=7");
    exec(b->connection(), "UPDATE shared_source_events SET created_at='2032-07-07T00:00:00Z'");
    exec(b->connection(), "UPDATE cognizer_presence_log SET id='renamed-' || cognizer_id");
    EXPECT_EQ(digest(b->connection(), kTenant), base_a);

    // 2. 右脑 cognizer_presence_log(engram_id 不在 source_unit_meta 中)不得污染 source_presence。
    exec(b->connection(),
         "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel) "
         "VALUES('right-p','default','carol','untracked-right-engram','2026-01-02T00:09:00Z','default')");
    EXPECT_EQ(digest(b->connection(), kTenant), base_a);

    // 3. 左脑 4 张表的真实内容变更都必须改变摘要。
    // (a) 左脑 cognizer_presence_log
    const std::string eng_id = out_b.engram_refs.at(0);
    exec(b->connection(),
         ("INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel) "
          "VALUES('left-p','default','carol','" + eng_id + "','2026-01-02T00:02:00Z','default')")
             .c_str());
    const std::string after_presence = digest(b->connection(), kTenant);
    EXPECT_NE(after_presence, base_a);

    // (b) source_unit_vectors 向量内容
    exec(b->connection(), "UPDATE source_unit_vectors SET index_vector=zeroblob(32) WHERE clause_id='c0'");
    const std::string after_vec = digest(b->connection(), kTenant);
    EXPECT_NE(after_vec, after_presence);

    // (c) source_unit_meta 内容
    exec(b->connection(), "UPDATE source_unit_meta SET speaker='eve' WHERE clause_id='c0'");
    const std::string after_meta = digest(b->connection(), kTenant);
    EXPECT_NE(after_meta, after_vec);

    // (d) shared_source_events 内容
    exec(b->connection(), "UPDATE shared_source_events SET seq=99 WHERE event_key='shared-1'");
    const std::string after_sse = digest(b->connection(), kTenant);
    EXPECT_NE(after_sse, after_meta);

    // 4. 其他租户的左脑数据不得进入 kTenant 摘要。
    (void)retain_shared_source_event(
        *a, "other", "shared-other", {"carol"},
        nlohmann::json::array({make_shared_turn("carol", "other tenant", "s-o", 0, {"carol"},
                                                "2026-01-03T00:00:00Z")})
            .dump(),
        "", kEpoch);
    EXPECT_EQ(digest(a->connection(), kTenant), base_a);
}

TEST(MemoryDigest, NestedContentIdsAreInvariantAcrossBatchSizesAndOrders) {
    auto a = make_adapter();
    auto& conn = a->connection();
    insert_engram(conn, "eng-n1", "ch-n1");

    // Seed inner -> mid -> outer nested chain in statements.
    insert_statement(conn, StatementSpec{.id = "inner-1", .object_value = "launch ready", .engram_id = "eng-n1"});
    persistence::Stmt ins_mid(
        conn.raw(),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,modality,"
        "polarity,confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,nesting_depth,"
        "created_at,updated_at) VALUES(?1,?2,'bob','first_person','cognizer','alice',"
        "'believes','statement',?3,'h-mid','believes','pos',0.8,'2026-01-01T00:00:00Z',"
        "0.5,'{}',0.0,'2026-10-28T00:00:00Z','tom_inferred','[]','consolidated','approved',"
        "1,'2026-10-28T00:00:00Z','2026-10-28T00:00:00Z')");
    ins_mid.bind("mid-1", kTenant, "inner-1");
    ins_mid.step_done();

    persistence::Stmt ins_outer(
        conn.raw(),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,modality,"
        "polarity,confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,nesting_depth,"
        "created_at,updated_at) VALUES(?1,?2,'carol','first_person','cognizer','bob',"
        "'believes','statement',?3,'h-out','believes','pos',0.8,'2026-01-01T00:00:00Z',"
        "0.5,'{}',0.0,'2026-10-28T00:00:00Z','tom_inferred','[]','consolidated','approved',"
        "2,'2026-10-28T00:00:00Z','2026-10-28T00:00:00Z')");
    ins_outer.bind("outer-1", kTenant, "mid-1");
    ins_outer.step_done();

    const std::string cid_outer_only = content_ids(conn, kTenant, {"outer-1"}).at("outer-1");
    const std::string cid_outer_first = content_ids(conn, kTenant, {"outer-1", "mid-1", "inner-1"}).at("outer-1");
    const std::string cid_inner_first = content_ids(conn, kTenant, {"inner-1", "mid-1", "outer-1"}).at("outer-1");
    EXPECT_NE(cid_outer_only, "missing");
    EXPECT_EQ(cid_outer_first, cid_outer_only);
    EXPECT_EQ(cid_inner_first, cid_outer_only);

    // Clone into b with completely different statement UUIDs and check full digest equals.
    auto b = make_adapter();
    auto& bconn = b->connection();
    insert_engram(bconn, "eng-n2", "ch-n1");
    insert_statement(bconn, StatementSpec{.id = "u-inner", .object_value = "launch ready", .engram_id = "eng-n2"});
    persistence::Stmt b_mid(
        bconn.raw(),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,modality,"
        "polarity,confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,nesting_depth,"
        "created_at,updated_at) VALUES(?1,?2,'bob','first_person','cognizer','alice',"
        "'believes','statement',?3,'h-mid','believes','pos',0.8,'2026-01-01T00:00:00Z',"
        "0.5,'{}',0.0,'2026-10-28T00:00:00Z','tom_inferred','[]','consolidated','approved',"
        "1,'2026-10-28T00:00:00Z','2026-10-28T00:00:00Z')");
    b_mid.bind("u-mid", kTenant, "u-inner");
    b_mid.step_done();
    persistence::Stmt b_outer(
        bconn.raw(),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,modality,"
        "polarity,confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,nesting_depth,"
        "created_at,updated_at) VALUES(?1,?2,'carol','first_person','cognizer','bob',"
        "'believes','statement',?3,'h-out','believes','pos',0.8,'2026-01-01T00:00:00Z',"
        "0.5,'{}',0.0,'2026-10-28T00:00:00Z','tom_inferred','[]','consolidated','approved',"
        "2,'2026-10-28T00:00:00Z','2026-10-28T00:00:00Z')");
    b_outer.bind("u-outer", kTenant, "u-mid");
    b_outer.step_done();

    EXPECT_EQ(content_ids(bconn, kTenant, {"u-outer"}).at("u-outer"), cid_outer_only);
    EXPECT_EQ(digest(a->connection(), kTenant), digest(b->connection(), kTenant));
}

TEST(MemoryDigest, UpgradedV40AndV41PreserveDigestAndHolderCutoffsAffectDigest) {
    // 1. P2 #18: Schema 41->42 (and 40->42) migrations preserve identical logical digests
    //    vs native 42 equivalent writes (normalizing witness_provenance, receipt_version,
    //    request_sha256, resolved_audience_json, audience_authoritative, and content_id).
    auto native_db = make_adapter();
    auto up41_db = make_adapter();
    for (auto* ad : {native_db.get(), up41_db.get()}) {
        auto& conn = ad->connection();
        insert_engram(conn, "eng-mig", "ch-mig");
        insert_statement(conn, StatementSpec{.id = "s-mig", .object_value = "parity", .engram_id = "eng-mig"});
        ASSERT_EQ(sqlite3_exec(
            conn.raw(),
            "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
            "audience_json,turn_index,observed_at,provenance,content_id) "
            "VALUES('default','eng-mig','c0','alice','s-mig','[\"alice\"]',0,'2026-01-01T00:00:00Z','source_time','cid-v42');"
            "INSERT INTO shared_source_events(tenant_id,event_key,payload_sha256,engram_refs_json,"
            "unit_content_ids_json,documents,turns,audience_rows,seq,created_at,"
            "resolved_audience_json,receipt_version,request_sha256) "
            "VALUES('default','ev-mig','sha-1','[\"eng-mig\"]','[]',1,1,1,1,'2026-01-01T00:00:00Z','[]',1,'');"
            "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) "
            "VALUES('p-mig','default','alice','eng-mig','2026-01-01T00:00:00Z','default','legacy');",
            nullptr, nullptr, nullptr), SQLITE_OK);
    }

    // Downgrade up41_db -> v41 and re-migrate to latest.
    up41_db->connection().exec(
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
    persistence::MigrationRunner(up41_db->connection().raw()).migrate_to_latest();

    const std::string base41 = digest(native_db->connection(), kTenant);
    EXPECT_EQ(base41, digest(up41_db->connection(), kTenant));

    // P1 #2: source_unit_meta.content_id IS hashed in v41+ digests, so changing content_id changes digest!
    {
        up41_db->connection().exec(
            "UPDATE source_unit_meta SET content_id='cid-mutated' WHERE engram_ref='eng-mig'");
        EXPECT_NE(base41, digest(up41_db->connection(), kTenant));
    }

    // Genuine v40 -> latest upgrade (before shared_source_events / content_id / witness_provenance existed).
    auto native40_equiv = make_adapter();
    auto up40_db = make_adapter();
    const std::string v40_payload =
        "@starling/source-turn-v3 {\"speaker\":\"alice\",\"text\":\"parity40\","
        "\"audience\":[\"alice\"],\"session_id\":\"s-v40\",\"turn_index\":0,"
        "\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-01-01T00:00:00Z\"}";
    const std::string expected_v40_cid = retrieval::legacy_raw_source_unit_content_id(
        "s-v40", 0, "alice", "parity40", {"alice"}, "2026-01-01T00:00:00Z", "source_time");
    for (auto* ad : {native40_equiv.get(), up40_db.get()}) {
        auto& conn = ad->connection();
        insert_engram(conn, "eng-v40", "ch-v40");
        {
            persistence::Stmt pl(conn.raw(),
                "UPDATE engrams SET payload_inline=?1 WHERE id='eng-v40' AND tenant_id='default'");
            sqlite3_bind_blob(pl.raw(), 1, v40_payload.data(),
                              static_cast<int>(v40_payload.size()), SQLITE_TRANSIENT);
            pl.step_done();
        }
        insert_statement(conn, StatementSpec{.id = "s-v40", .object_value = "parity40", .engram_id = "eng-v40"});
        persistence::Stmt sum_ins(conn.raw(),
            "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
            "audience_json,turn_index,observed_at,provenance,content_id) "
            "VALUES('default','eng-v40','c0','alice','s-v40','[\"alice\"]',0,'2026-01-01T00:00:00Z','source_time',?1)");
        sum_ins.bind(expected_v40_cid);
        sum_ins.step_done();
        ASSERT_EQ(sqlite3_exec(
            conn.raw(),
            "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) "
            "VALUES('p-v40','default','alice','eng-v40','2026-01-01T00:00:00Z','default','legacy');",
            nullptr, nullptr, nullptr), SQLITE_OK);
    }
    up40_db->connection().exec(
        "DROP TABLE IF EXISTS shared_source_events;"
        "DROP TABLE IF EXISTS holder_read_cutoffs;"
        "DROP TABLE IF EXISTS commitment_transitions;"
        "DROP TABLE IF EXISTS source_unit_backfill_unresolved;"
        "DROP TABLE IF EXISTS zvec_vectors;"
        "ALTER TABLE statements DROP COLUMN audience_authoritative;"
        "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
        "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
        "DROP INDEX IF EXISTS idx_source_unit_meta_content_id;"
        "ALTER TABLE source_unit_meta DROP COLUMN content_id;"
        "ALTER TABLE events DROP COLUMN audience_json;"
        "DELETE FROM migration_data_state WHERE name='backfill_source_content_ids_v1';"
        "DELETE FROM schema_migrations WHERE version >= 41;");
    const std::string frozen_v40_digest = digest(up40_db->connection(), kTenant);
    persistence::MigrationRunner(up40_db->connection().raw()).migrate_to_latest();
    const std::string upgraded_v40_digest = digest(up40_db->connection(), kTenant);
    EXPECT_EQ(frozen_v40_digest, upgraded_v40_digest);
    EXPECT_EQ(digest(native40_equiv->connection(), kTenant), upgraded_v40_digest);

    // P2 #17: holder_read_cutoffs changes ARE reflected in library_digest!
    native_db->connection().exec(
        "INSERT INTO holder_read_cutoffs(tenant_id,holder_id,cutoff_ts) "
        "VALUES('default','alice','2026-06-01T00:00:00Z')");
    EXPECT_NE(digest(native_db->connection(), kTenant), base41);
}

}  // namespace starling::memoryops
