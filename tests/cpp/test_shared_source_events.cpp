#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/crypto/sha256.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/extractor/fake_llm_adapter.hpp"
#include "starling/governance/world_store.hpp"
#include "starling/governance/write_gate.hpp"
#include "starling/memory/memory_events.hpp"
#include "starling/memory/memory_ops.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/retrieval/source_retriever.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace starling::memoryops {
namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr const char* kTenant = "default";
constexpr const char* kEpoch = "2026-01-01T00:00:00Z";
constexpr const char* kCannedJson =
    R"JSON([{"holder":"alice","holder_perspective":"FIRST_PERSON","subject":"Bob","predicate":"responsible_for","object":"auth","modality":"BELIEVES","polarity":"POS","nesting_depth":0}])JSON";

std::unique_ptr<persistence::SqliteAdapter> make_adapter() {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    return adapter;
}

std::int64_t count_rows(persistence::Connection& conn, const char* sql) {
    persistence::Stmt stmt(conn.raw(), sql);
    EXPECT_TRUE(stmt.step_row());
    return sqlite3_column_int64(stmt.raw(), 0);
}

std::string text_cell(persistence::Connection& conn, const char* sql, std::string_view arg) {
    persistence::Stmt stmt(conn.raw(), sql);
    stmt.bind(arg);
    if (!stmt.step_row()) {
        return {};
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* raw = reinterpret_cast<const char*>(sqlite3_column_text(stmt.raw(), 0));
    return raw != nullptr ? std::string(raw) : std::string();
}

Json make_turn(std::string_view speaker, std::string_view text, std::string_view session_id,
               std::int64_t turn_index, const std::vector<std::string>& audience,
               std::optional<std::string_view> observed_at = std::nullopt,
               std::optional<std::string_view> provenance = std::nullopt) {
    Json turn = {
        {"speaker", speaker},
        {"text", text},
        {"session_id", session_id},
        {"turn_index", turn_index},
        {"audience", audience},
        {"turn_id", nullptr},
    };
    if (observed_at.has_value()) {
        turn["observed_at"] = *observed_at;
    } else {
        turn["observed_at"] = nullptr;
    }
    if (provenance.has_value()) {
        turn["provenance"] = *provenance;
    }
    return turn;
}

class TempDir {
public:
    TempDir() {
        static std::atomic<int> counter{0};
        path_ = fs::temp_directory_path() /
                ("starling-shared-source-" + std::to_string(::getpid()) + "-" +
                 std::to_string(++counter));
        fs::remove_all(path_);
        fs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code err;
        fs::remove_all(path_, err);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    [[nodiscard]] const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

void seed_unit_with_cid(persistence::Connection& conn, std::string_view engram_id,
                        std::string_view content_id, std::string_view speaker,
                        std::string_view text, const std::vector<std::string>& audience,
                        std::string_view observed_at) {
    const Json turn = {
        {"speaker", speaker},
        {"text", text},
        {"audience", audience},
        {"session_id", "scene-manual"},
        {"turn_index", 0},
        {"provenance", "source_time"},
        {"turn_id", nullptr},
        {"observed_at", observed_at},
    };
    const std::string payload =
        extractor::claim_source_turn_payload(Json::array({turn}).dump(), false, false);
    const std::string hash = "hash-" + std::string(engram_id);

    persistence::Stmt ins_eng(
        conn.raw(),
        "INSERT INTO engrams(id,tenant_id,adapter_name,source_item_id,source_version,chunk_index,"
        "content_hash,source_kind,ingest_policy,ingest_mode,privacy_class,retention_mode,"
        "payload_inline,created_at) "
        "VALUES(?1,?2,'manual',?1,'1',0,?3,'user_input','store','whole_record','internal',"
        "'audit_retain',?4,?5)");
    ins_eng.bind(engram_id, kTenant, hash, payload, observed_at);
    ins_eng.step_done();

    persistence::Stmt ins_meta(
        conn.raw(),
        "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
        "audience_json,turn_index,observed_at,provenance,content_id) "
        "VALUES(?1,?2,'c0',?3,'scene-manual',?4,0,?5,'source_time',?6)");
    ins_meta.bind(kTenant, engram_id, speaker, Json(audience).dump(), observed_at, content_id);
    ins_meta.step_done();

    for (const auto& who : audience) {
        const std::string pid = who + ":" + std::string(engram_id);
        persistence::Stmt ins_pres(
            conn.raw(),
            "INSERT OR IGNORE INTO cognizer_presence_log"
            "(id,tenant_id,cognizer_id,engram_id,observed_at,channel) "
            "VALUES(?1,?2,?3,?4,?5,'default')");
        ins_pres.bind(pid, kTenant, who, engram_id, observed_at);
        ins_pres.step_done();
    }
}

}  // namespace

TEST(SharedSourceEvents, IdempotentAcceptAndConflict) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();

    const Json empty_aud = Json::array({
        make_turn("alice", "no listeners", "s1", 0, {}, "2026-01-01T00:00:00Z", "source_time"),
    });
    EXPECT_THROW(
        (void)retain_shared_source_event(*adapter, kTenant, "ev-empty", {"alice"},
                                         empty_aud.dump(), "", kEpoch),
        std::invalid_argument);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events"), 0);

    const Json turns = Json::array({
        make_turn("alice", "the gate key is under the pine", "s1", 0, {"bob", "alice"},
                  "2026-01-01T00:05:00Z", "source_time"),
    });
    const auto first = retain_shared_source_event(*adapter, kTenant, "ev-1", {"alice", "bob"},
                                                  turns.dump(), "", kEpoch);
    EXPECT_EQ(first.outcome, "accepted");
    EXPECT_EQ(first.documents, 1U);
    EXPECT_EQ(first.turns, 1U);
    EXPECT_EQ(first.audience_rows, 2U);
    EXPECT_EQ(first.seq, 0);
    EXPECT_EQ(first.created_at, kEpoch);
    ASSERT_EQ(first.engram_refs.size(), 1U);
    ASSERT_EQ(first.unit_content_ids.size(), 1U);
    EXPECT_EQ(first.unit_content_ids[0].size(), 64U);
    EXPECT_EQ(first.unit_content_ids[0],
              retrieval::source_unit_content_id(
                  "s1", 0, "alice", "the gate key is under the pine",
                  std::vector<std::string>{"alice", "bob"},
                  "2026-01-01T00:05:00Z", "source_time"));
    EXPECT_EQ(text_cell(conn, "SELECT content_id FROM source_unit_meta WHERE tenant_id=?1",
                        kTenant),
              first.unit_content_ids[0]);

    // Advance next_seq via another event to verify idempotent retry preserves original seq/clock.
    const Json other_turns = Json::array({
        make_turn("bob", "copy that", "s1", 1, {"alice", "bob"},
                  "2026-01-01T00:06:00Z", "source_time"),
    });
    const auto other = retain_shared_source_event(*adapter, kTenant, "ev-other", {"alice", "bob"},
                                                  other_turns.dump(), "", kEpoch);
    EXPECT_EQ(other.outcome, "accepted");
    EXPECT_EQ(other.seq, 1);

    const Json retry_turns = Json::array({
        make_turn("alice", "the gate key is under the pine", "s1", 0, {"alice", "bob"},
                  "2026-01-01T00:05:00Z", "source_time"),
    });
    const auto retry = retain_shared_source_event(*adapter, kTenant, "ev-1", {"alice", "bob"},
                                                  retry_turns.dump(), "", kEpoch);
    EXPECT_EQ(retry.outcome, "idempotent");
    EXPECT_EQ(retry.seq, first.seq);
    EXPECT_EQ(retry.created_at, first.created_at);
    EXPECT_EQ(retry.engram_refs, first.engram_refs);
    EXPECT_EQ(retry.unit_content_ids, first.unit_content_ids);
    EXPECT_EQ(retry.documents, first.documents);
    EXPECT_EQ(retry.turns, first.turns);
    EXPECT_EQ(retry.audience_rows, first.audience_rows);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events"), 2);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM source_unit_meta"), 2);

    // Same key with changed text must throw EventConflict.
    const Json changed_turns = Json::array({
        make_turn("alice", "the gate key is under the oak", "s1", 0, {"alice", "bob"},
                  "2026-01-01T00:05:00Z", "source_time"),
    });
    EXPECT_THROW(
        (void)retain_shared_source_event(*adapter, kTenant, "ev-1", {"alice", "bob"},
                                         changed_turns.dump(), "", kEpoch),
        EventConflict);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events"), 2);
}

TEST(SharedSourceEvents, V4ObserverOnlyRoundTrip) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();

    const Json narrator_turn = Json::array({
        make_turn("", "A bell rings in the square.", "scene-v4", 0, {"bob"},
                  "2026-02-01T00:00:00Z", "source_time"),
    });
    const Json bystander_turn = Json::array({
        make_turn("alice", "Bob heard Alice from across the yard.", "scene-v4", 1, {"bob"},
                  "2026-02-01T00:01:00Z", "source_time"),
    });

    // v3 strict mode rejects both empty speaker and speaker outside audience.
    EXPECT_THROW((void)extractor::claim_source_turn_payload(narrator_turn.dump(), false, false),
                 std::runtime_error);
    EXPECT_THROW((void)extractor::claim_source_turn_payload(bystander_turn.dump(), false, false),
                 std::runtime_error);
    EXPECT_THROW((void)retain_shared_source_event(*adapter, kTenant, "v3-reject-empty", {"bob"},
                                                  narrator_turn.dump(), "", kEpoch, false),
                 std::invalid_argument);
    EXPECT_THROW((void)retain_shared_source_event(*adapter, kTenant, "v3-reject-outside",
                                                  {"alice", "bob"}, bystander_turn.dump(), "",
                                                  kEpoch, false),
                 std::invalid_argument);

    // v4 observer-only allows both and round-trips through claim_source_units.
    const std::string v4_payload =
        extractor::claim_source_turn_payload(narrator_turn.dump(), false, true);
    EXPECT_EQ(v4_payload.rfind("@starling/source-turn-v4 ", 0), 0U);
    const auto parsed_units = Json::parse(extractor::claim_source_units(v4_payload));
    ASSERT_EQ(parsed_units.size(), 1U);
    EXPECT_EQ(parsed_units[0]["speaker"], "");
    EXPECT_EQ(parsed_units[0]["utterance"], "A bell rings in the square.");
    EXPECT_EQ(parsed_units[0]["audience"], Json::array({"bob"}));

    const Json combined = Json::array({narrator_turn[0], bystander_turn[0]});
    const auto saved = retain_shared_source_event(
        *adapter, kTenant, "v4-ok", {"alice", "bob"}, combined.dump(), "", kEpoch, true);
    EXPECT_EQ(saved.outcome, "accepted");
    EXPECT_EQ(saved.documents, 1U);
    EXPECT_EQ(saved.turns, 2U);
    EXPECT_EQ(saved.audience_rows, 1U);
    ASSERT_EQ(saved.engram_refs.size(), 1U);
    ASSERT_EQ(saved.unit_content_ids.size(), 2U);

    const std::string stored_payload =
        text_cell(conn, "SELECT CAST(payload_inline AS TEXT) FROM engrams WHERE id=?1",
                  saved.engram_refs[0]);
    EXPECT_EQ(stored_payload.rfind("@starling/source-turn-v4 ", 0), 0U);
    const auto stored_units = Json::parse(extractor::claim_source_units(stored_payload));
    ASSERT_EQ(stored_units.size(), 2U);
    EXPECT_EQ(stored_units[0]["speaker"], "");
    EXPECT_EQ(stored_units[0]["utterance"], "A bell rings in the square.");
    EXPECT_EQ(stored_units[1]["speaker"], "alice");
    EXPECT_EQ(stored_units[1]["utterance"], "Bob heard Alice from across the yard.");

    // Presence and resolution are strictly scoped to audience (bob), never alice.
    cognizer::KnowledgeFrontier frontier(*adapter);
    const auto bob_units = resolve_source_units(
        *adapter, frontier, kTenant, "bob", saved.unit_content_ids, "2026-02-01T00:05:00Z");
    ASSERT_TRUE(bob_units.at(saved.unit_content_ids[0]).has_value());
    EXPECT_EQ(bob_units.at(saved.unit_content_ids[0])->speaker, "");
    EXPECT_EQ(bob_units.at(saved.unit_content_ids[0])->text, "A bell rings in the square.");
    ASSERT_TRUE(bob_units.at(saved.unit_content_ids[1]).has_value());
    EXPECT_EQ(bob_units.at(saved.unit_content_ids[1])->speaker, "alice");

    const auto alice_units = resolve_source_units(
        *adapter, frontier, kTenant, "alice", saved.unit_content_ids, "2026-02-01T00:05:00Z");
    EXPECT_FALSE(alice_units.at(saved.unit_content_ids[0]).has_value());
    EXPECT_FALSE(alice_units.at(saved.unit_content_ids[1]).has_value());
}

TEST(SharedSourceEvents, LogicalClockMonotonicityAcrossTables) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    EXPECT_EQ(next_seq(conn, kTenant), 0);

    extractor::FakeLLMAdapter llm;
    llm.set_default_response(extractor::LLMResponse{.raw_xml = kCannedJson, .ok = true});
    RememberParams params;
    params.tenant_id = kTenant;
    params.holder_id = "alice";
    params.interlocutor = "bob";
    params.adapter_name = "facade";
    params.source_prefix = "mem-";

    const auto ev0 =
        remember_event(*adapter, llm, params, RememberPrompts{}, "right-0", "Bob owns auth", kEpoch);
    EXPECT_EQ(ev0.outcome, "accepted");
    EXPECT_EQ(next_seq(conn, kTenant), 1);

    const Json shared_turn = Json::array({
        make_turn("alice", "the lantern is lit", "s-clock", 0, {"alice", "bob"}),
    });
    const auto ev1 = retain_shared_source_event(*adapter, kTenant, "left-1", {"alice", "bob"},
                                                shared_turn.dump(), "", kEpoch);
    EXPECT_EQ(ev1.outcome, "accepted");
    EXPECT_EQ(ev1.seq, 1);
    EXPECT_EQ(ev1.created_at, "2026-01-01T00:00:01Z");
    EXPECT_EQ(next_seq(conn, kTenant), 2);
    EXPECT_EQ(text_cell(conn, "SELECT observed_at FROM source_unit_meta WHERE tenant_id=?1",
                        kTenant),
              "2026-01-01T00:00:01Z");
    EXPECT_EQ(text_cell(conn, "SELECT provenance FROM source_unit_meta WHERE tenant_id=?1",
                        kTenant),
              "ingest_clock");

    const auto ev2 = remember_event(*adapter, llm, params, RememberPrompts{}, "right-2",
                                    "Bob reviewed auth", kEpoch);
    EXPECT_EQ(ev2.outcome, "accepted");
    EXPECT_EQ(next_seq(conn, kTenant), 3);

    // Retrying left-1 after seq moved to 3 must stay idempotent with seq=1 and no clock drift.
    const auto retry = retain_shared_source_event(*adapter, kTenant, "left-1", {"alice", "bob"},
                                                  shared_turn.dump(), "", kEpoch);
    EXPECT_EQ(retry.outcome, "idempotent");
    EXPECT_EQ(retry.seq, 1);
    EXPECT_EQ(retry.created_at, "2026-01-01T00:00:01Z");
    EXPECT_EQ(retry.unit_content_ids, ev1.unit_content_ids);
    EXPECT_EQ(next_seq(conn, kTenant), 3);
}

TEST(SharedSourceEvents, ResolveSourceUnitsIsolationAndPrefixAmbiguity) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    const Json shared_turns = Json::array({
        make_turn("alice", "Meet at the library", "s-res", 0, {"alice", "bob"},
                  "2026-02-01T00:00:00Z", "source_time"),
    });
    const Json private_turns = Json::array({
        make_turn("bob", "Secret diary entry", "s-res", 1, {"bob"},
                  "2026-02-01T00:01:00Z", "source_time"),
    });
    const auto shared = retain_shared_source_event(*adapter, kTenant, "k-shared", {"alice", "bob"},
                                                   shared_turns.dump(), "", kEpoch);
    const auto priv = retain_shared_source_event(*adapter, kTenant, "k-priv", {"bob"},
                                                 private_turns.dump(), "", kEpoch);
    const std::string& shared_cid = shared.unit_content_ids.at(0);
    const std::string& priv_cid = priv.unit_content_ids.at(0);
    const std::string shared_prefix = shared_cid.substr(0, 12);

    // Before observed_at -> invisible.
    const auto too_early = resolve_source_units(
        *adapter, frontier, kTenant, "alice", {shared_cid, shared_prefix}, "2026-01-15T00:00:00Z");
    EXPECT_FALSE(too_early.at(shared_cid).has_value());
    EXPECT_FALSE(too_early.at(shared_prefix).has_value());

    // For alice: shared unit resolves via full 64-hex and 12-hex prefix; bob's unit is missing.
    const auto alice_res = resolve_source_units(
        *adapter, frontier, kTenant, "alice", {shared_cid, shared_prefix, priv_cid, "not-a-hex-id"},
        "2026-02-01T00:05:00Z");
    ASSERT_TRUE(alice_res.at(shared_cid).has_value());
    EXPECT_EQ(alice_res.at(shared_cid)->content_id, shared_cid);
    EXPECT_EQ(alice_res.at(shared_cid)->engram_ref, shared.engram_refs[0]);
    EXPECT_EQ(alice_res.at(shared_cid)->clause_id, "c0");
    EXPECT_EQ(alice_res.at(shared_cid)->speaker, "alice");
    EXPECT_EQ(alice_res.at(shared_cid)->text, "Meet at the library");
    EXPECT_EQ(alice_res.at(shared_cid)->observed_at, "2026-02-01T00:00:00Z");
    EXPECT_EQ(alice_res.at(shared_cid)->provenance, "source_time");

    ASSERT_TRUE(alice_res.at(shared_prefix).has_value());
    EXPECT_EQ(alice_res.at(shared_prefix)->content_id, shared_cid);
    EXPECT_EQ(alice_res.at(shared_prefix)->text, "Meet at the library");
    EXPECT_FALSE(alice_res.at(priv_cid).has_value());
    EXPECT_FALSE(alice_res.at("not-a-hex-id").has_value());

    // Bob can see his private unit.
    const auto bob_res = resolve_source_units(
        *adapter, frontier, kTenant, "bob", {priv_cid}, "2026-02-01T00:05:00Z");
    ASSERT_TRUE(bob_res.at(priv_cid).has_value());
    EXPECT_EQ(bob_res.at(priv_cid)->text, "Secret diary entry");

    // Prefix collision across different holders does NOT leak to alice when only 1 is visible.
    const std::string cid_a = "deadbeefcafe" + std::string(52, '0');
    const std::string cid_b = "deadbeefcafe" + std::string(52, '1');
    seed_unit_with_cid(conn, "eng-col-a", cid_a, "alice", "visible to alice", {"alice"},
                       "2026-02-01T00:02:00Z");
    seed_unit_with_cid(conn, "eng-col-b", cid_b, "bob", "private to bob", {"bob"},
                       "2026-02-01T00:02:00Z");
    const auto alice_single_prefix = resolve_source_units(
        *adapter, frontier, kTenant, "alice", {"deadbeefcafe"}, "2026-02-01T00:05:00Z");
    ASSERT_TRUE(alice_single_prefix.at("deadbeefcafe").has_value());
    EXPECT_EQ(alice_single_prefix.at("deadbeefcafe")->content_id, cid_a);

    // Two distinct visible units sharing the same 12-hex prefix must throw ambiguous_source_prefix.
    const std::string cid_a2 = "deadbeefcafe" + std::string(52, '2');
    seed_unit_with_cid(conn, "eng-col-a2", cid_a2, "alice", "second visible to alice", {"alice"},
                       "2026-02-01T00:03:00Z");
    try {
        (void)resolve_source_units(*adapter, frontier, kTenant, "alice", {"deadbeefcafe"},
                                   "2026-02-01T00:05:00Z");
        FAIL() << "Expected std::invalid_argument";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string_view(err.what()), "ambiguous_source_prefix");
    }
}

TEST(SharedSourceEvents, WorldStatsCountsSourceUnits) {
    const TempDir tmp;
    const std::string db_path = (tmp.path() / "world.db").string();
    {
        auto adapter = persistence::SqliteAdapter::open(db_path);
        EXPECT_EQ(governance::world_stats(db_path, kTenant).source_units, 0);

        const Json turns = Json::array({
            make_turn("alice", "unit one", "s-stats", 0, {"alice", "bob"},
                      "2026-01-01T00:00:00Z", "source_time"),
            make_turn("bob", "unit two", "s-stats", 1, {"alice", "bob"},
                      "2026-01-01T00:01:00Z", "source_time"),
        });
        (void)retain_shared_source_event(*adapter, kTenant, "ev-stats-1", {"alice", "bob"},
                                         turns.dump(), "", kEpoch);

        const Json other_turns = Json::array({
            make_turn("carol", "other tenant unit", "s-stats", 0, {"carol"},
                      "2026-01-01T00:02:00Z", "source_time"),
        });
        (void)retain_shared_source_event(*adapter, "other", "ev-stats-2", {"carol"},
                                         other_turns.dump(), "", kEpoch);
        adapter->close();
    }

    const auto stats = governance::world_stats(db_path, kTenant);
    EXPECT_EQ(stats.source_units, 2);
    EXPECT_EQ(governance::world_stats(db_path, "other").source_units, 1);
    EXPECT_EQ(governance::world_stats(db_path, "missing").source_units, 0);

    // Pre-0037 database without source_unit_meta returns source_units == 0 without throwing.
    const std::string legacy_db = (tmp.path() / "legacy.db").string();
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(legacy_db.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "CREATE TABLE engrams(id TEXT, tenant_id TEXT, created_at TEXT);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);
    EXPECT_EQ(governance::world_stats(legacy_db, kTenant).source_units, 0);
}

TEST(SharedSourceEvents, WriteGateAndClearTenantIsolation) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    const Json turns = Json::array({
        make_turn("alice", "tenant one unit", "s-gate", 0, {"alice", "bob"},
                  "2026-01-01T00:00:00Z", "source_time"),
    });
    const Json other_turns = Json::array({
        make_turn("carol", "tenant two unit", "s-gate", 0, {"carol"},
                  "2026-01-01T00:00:00Z", "source_time"),
    });
    ASSERT_EQ(retain_shared_source_event(*adapter, kTenant, "k1", {"alice", "bob"},
                                         turns.dump(), "", kEpoch).outcome,
              "accepted");
    ASSERT_EQ(retain_shared_source_event(*adapter, "other", "k1", {"carol"},
                                         other_turns.dump(), "", kEpoch).outcome,
              "accepted");

    adapter->set_write_admit([] { return false; });
    EXPECT_THROW(
        (void)retain_shared_source_event(*adapter, kTenant, "k2", {"alice"},
                                         turns.dump(), "", kEpoch),
        governance::WriteGateRejected);
    adapter->set_write_admit({});
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events WHERE tenant_id='default'"),
              1);

    const auto cleared = clear_tenant(*adapter, kTenant);
    EXPECT_EQ(cleared.deleted.at("shared_source_events"), 1);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events WHERE tenant_id='default'"),
              0);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events WHERE tenant_id='other'"),
              1);
    EXPECT_EQ(next_seq(conn, kTenant), 0);
    EXPECT_EQ(next_seq(conn, "other"), 1);
}

TEST(SharedSourceEvents, RequiredHolderEnforcedAtomicallyAfterGroupExpansion) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);
    // alice was in "team" [00:00:00Z, 00:00:02Z); bob stays in "team" indefinitely.
    frontier.record_group_membership(kTenant, "alice", "team",
                                     "2026-01-01T00:00:00Z", conn);
    conn.exec("UPDATE cognizer_group_membership SET left_at='2026-01-01T00:00:02Z' "
              "WHERE tenant_id='default' AND cognizer_id='alice' AND group_id='team'");
    frontier.record_group_membership(kTenant, "bob", "team", "2026-01-01T00:00:00Z", conn);

    // Advance seq clock to 3 (so next retain gets seq=3 => created_at=00:00:03Z after alice departed).
    const Json pad = Json::array({
        make_turn("bob", "pad", "s-pad", 0, {"bob"}),
    });
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(retain_shared_source_event(*adapter, kTenant, "pad-" + std::to_string(i), {"bob"},
                                             pad.dump(), "", kEpoch).outcome,
                  "accepted");
    }
    const Json team_turn = Json::array({
        make_turn("bob", "team debrief", "s-race", 0, {"group:team"}),
    });
    // alice holds a handle, claims she's allowed, but by seq=3 clock alice already left group:team.
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "race-key", {"alice", "bob"}, team_turn.dump(),
                     "", kEpoch, false, "alice"),
                 std::invalid_argument);
    EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events WHERE event_key='race-key'"), 0);
    EXPECT_EQ(next_seq(conn, kTenant), 3);

    // bob IS a member -> succeeds; then replay of same key under carol must NOT leak receipt!
    const auto bob_ok = retain_shared_source_event(
        *adapter, kTenant, "race-ok", {"alice", "bob", "carol"}, team_turn.dump(),
        "", kEpoch, false, "bob");
    EXPECT_EQ(bob_ok.outcome, "accepted");
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "race-ok", {"alice", "bob", "carol"}, team_turn.dump(),
                     "", kEpoch, false, "carol"),
                 std::invalid_argument);
}

TEST(SharedSourceEvents, HistoricalResolutionRespectsEngramCreatedAtAndRetention) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    const Json turns = Json::array({
        make_turn("alice", "backfilled memory", "s-hist", 0, {"alice"},
                  "2026-06-01T00:00:00Z", "source_time"),
    });
    const auto saved = retain_shared_source_event(
        *adapter, kTenant, "k-hist", {"alice"}, turns.dump(),
        "2026-06-10T00:00:00Z", kEpoch);
    const std::string& cid = saved.unit_content_ids.at(0);
    const std::string prefix = cid.substr(0, 12);

    // Between observed_at (Jun 01) and engram created_at (Jun 10) -> must be "missing" (P1 #10).
    const auto between = resolve_source_units(
        *adapter, frontier, kTenant, "alice", {cid, prefix}, "2026-06-05T00:00:00Z");
    EXPECT_FALSE(between.at(cid).has_value());
    EXPECT_FALSE(between.at(prefix).has_value());

    // At engram created_at -> resolves both full ID and 12-hex prefix.
    const auto at_create = resolve_source_units(
        *adapter, frontier, kTenant, "alice", {cid, prefix}, "2026-06-10T00:00:00Z");
    ASSERT_TRUE(at_create.at(cid).has_value());
    ASSERT_TRUE(at_create.at(prefix).has_value());

    // After erasure -> must be "missing".
    conn.exec("UPDATE engrams SET erased_at='2026-06-11T00:00:00Z'");
    const auto erased = resolve_source_units(
        *adapter, frontier, kTenant, "alice", {cid, prefix}, "2026-06-12T00:00:00Z");
    EXPECT_FALSE(erased.at(cid).has_value());
    EXPECT_FALSE(erased.at(prefix).has_value());
}

TEST(SharedSourceEvents, Schema40CompatibilityMigrationBackfillAndActioFractionalOffset) {
    const TempDir tmp;
    const std::string db_path = (tmp.path() / "s40.db").string();
    std::string legacy_engram;
    std::string expected_cid;
    {
        auto adapter = persistence::SqliteAdapter::open(db_path);
        auto& conn = adapter->connection();
        const Json turns = Json::array({
            make_turn("alice", "Legacy schema40 unit", "s40-scene", 0, {"alice"},
                      "2026-07-02T12:00:00.250000+02:00", "source_time"),
        });
        const std::string retained_json = retrieval::retain_source_turns(
            *adapter, kTenant, {"alice"}, turns.dump(), "2026-07-02T10:00:00.25Z");
        const auto retained = Json::parse(retained_json);
        legacy_engram = retained["engram_refs"].at(0).get<std::string>();
        expected_cid = retained["unit_content_ids"].at(0).get<std::string>();
        // Ensure a regular event exists in events table for schema-40 next_seq().
        extractor::FakeLLMAdapter llm;
        llm.set_default_response(extractor::LLMResponse{.raw_xml = kCannedJson, .ok = true});
        RememberParams p;
        p.tenant_id = kTenant;
        p.holder_id = "alice";
        p.interlocutor = "bob";
        p.adapter_name = "facade";
        p.source_prefix = "mem-";
        ASSERT_EQ(remember_event(*adapter, llm, p, RememberPrompts{}, "s40-ev", "hi", kEpoch).outcome,
                  "accepted");
        // Strip migrations 0041+0042 back down to authentic schema-40 shape.
        conn.exec("DROP TABLE IF EXISTS holder_read_cutoffs;");
        conn.exec("DROP TABLE IF EXISTS commitment_transitions;");
        conn.exec("DROP TABLE IF EXISTS source_unit_backfill_unresolved;");
        conn.exec("DROP TABLE IF EXISTS zvec_vectors;");
        conn.exec("ALTER TABLE statements DROP COLUMN audience_authoritative;");
        conn.exec("ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;");
        conn.exec("ALTER TABLE commitment_triggers DROP COLUMN fired_at;");
        conn.exec("DROP TABLE shared_source_events;");
        conn.exec("DROP INDEX IF EXISTS idx_source_unit_meta_content_id;");
        conn.exec("ALTER TABLE source_unit_meta DROP COLUMN content_id;");
        conn.exec("ALTER TABLE events DROP COLUMN audience_json;");
        conn.exec("DELETE FROM schema_migrations WHERE version>=41;");
        adapter->close();
    }

    // Read-only open on schema-40 seed works without migration or 0041 tables/columns (P1 #8 & P2 #3).
    {
        auto ro = persistence::SqliteAdapter::open_read_only(
            db_path, persistence::ReadOnlyFreeze::Frozen);
        EXPECT_TRUE(ro->schema_behind());
        EXPECT_EQ(next_seq(ro->connection(), kTenant), 1);

        cognizer::KnowledgeFrontier frontier(*ro);
        const auto hit = resolve_source_units(
            *ro, frontier, kTenant, "alice", {expected_cid, expected_cid.substr(0, 12)},
            "2026-07-02T12:00:00.250000+02:00");
        ASSERT_TRUE(hit.at(expected_cid).has_value());
        ASSERT_TRUE(hit.at(expected_cid.substr(0, 12)).has_value());
        EXPECT_EQ(hit.at(expected_cid)->observed_at, "2026-07-02T10:00:00.25Z");

        const auto miss = resolve_source_units(
            *ro, frontier, kTenant, "alice", {expected_cid}, "2026-07-02T10:00:00Z");
        EXPECT_FALSE(miss.at(expected_cid).has_value());
        ro->close();
    }

    // Opening normally migrates to latest, backfilling source_unit_meta.content_id (P1 #9).
    {
        auto rw = persistence::SqliteAdapter::open(db_path);
        EXPECT_EQ(text_cell(rw->connection(),
                            "SELECT content_id FROM source_unit_meta WHERE engram_ref=?1",
                            legacy_engram),
                  expected_cid);
        rw->close();
    }
}

TEST(SharedSourceEvents, Legacy60d6c19cOffsetReceiptAndEmptyContentIdAliasesRoundTrip) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    // 1. P1 #9: Seed an authentic pre-normalization 60d6c19c shared_source_events receipt
    //    computed over raw "+02:00" offset timestamps. Replay with same payload is idempotent;
    //    tampered payload or unauthorized holder fails cleanly.
    const std::string raw_created = "2026-07-02T12:00:00.25+02:00";
    const std::string raw_obs = "2026-07-02T12:00:00.250+02:00";
    const Json turns_legacy = Json::array({
        {{"speaker", "alice"}, {"text", "offset replay line"}, {"audience", {"alice"}},
         {"session_id", "s-off"}, {"turn_index", 0}, {"provenance", "source_time"},
         {"turn_id", nullptr}, {"observed_at", raw_obs}}
    });
    const Json legacy_sha_doc = {
        {"allow_observer_only", false},
        {"created_at", raw_created},
        {"epoch_iso", kEpoch},
        {"turns", turns_legacy},
    };
    const std::string legacy_sha = crypto::sha256_hex(legacy_sha_doc.dump());
    const std::string retained_json = retrieval::retain_source_turns(
        *adapter, kTenant, {"alice"}, turns_legacy.dump(), "2026-07-02T10:00:00.25Z");
    const auto retained = Json::parse(retained_json);
    const std::string eng_id = retained["engram_refs"].at(0).get<std::string>();
    const std::string canon_cid = retained["unit_content_ids"].at(0).get<std::string>();
    const std::string legacy_cid = retrieval::legacy_raw_source_unit_content_id(
        "s-off", 0, "alice", "offset replay line", {"alice"}, raw_obs, "source_time");
    ASSERT_NE(legacy_cid, canon_cid);

    {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,seq,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,created_at) "
            "VALUES(?1,'k-60d',?2,1,?3,?4,1,1,1,?5)");
        ins.bind(kTenant, legacy_sha, Json::array({eng_id}).dump(),
                 Json::array({legacy_cid}).dump(), raw_created);
        ins.step_done();
    }

    const auto idem = retain_shared_source_event(
        *adapter, kTenant, "k-60d", {"alice"}, turns_legacy.dump(), raw_created, kEpoch);
    EXPECT_EQ(idem.outcome, "idempotent");
    EXPECT_EQ(idem.unit_content_ids, (std::vector<std::string>{legacy_cid}));

    // Tampered text on the same legacy key raises EventConflict.
    const Json tampered_turns = Json::array({
        {{"speaker", "alice"}, {"text", "tampered text"}, {"audience", {"alice"}},
         {"session_id", "s-off"}, {"turn_index", 0}, {"provenance", "source_time"},
         {"turn_id", nullptr}, {"observed_at", raw_obs}}
    });
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "k-60d", {"alice"}, tampered_turns.dump(),
                     raw_created, kEpoch),
                 EventConflict);

    // Clear stored content_id and restore raw +02:00 observed_at (simulating unmigrated 60d6c19c metadata):
    // BOTH canonical UTC cid and raw legacy cid (exact + 12-hex prefix) resolve cleanly without
    // triggering a false ambiguous_source_prefix!
    {
        persistence::Stmt upd(
            conn.raw(),
            "UPDATE source_unit_meta SET observed_at=?1, content_id='' WHERE engram_ref=?2");
        upd.bind(raw_obs, eng_id);
        upd.step_done();
    }
    const auto resolved = resolve_source_units(
        *adapter, frontier, kTenant, "alice",
        {canon_cid, canon_cid.substr(0, 12), legacy_cid, legacy_cid.substr(0, 12)},
        "2026-07-02T10:00:00.25Z");
    ASSERT_TRUE(resolved.at(canon_cid).has_value());
    ASSERT_TRUE(resolved.at(canon_cid.substr(0, 12)).has_value());
    ASSERT_TRUE(resolved.at(legacy_cid).has_value());
    ASSERT_TRUE(resolved.at(legacy_cid.substr(0, 12)).has_value());
}

TEST(SharedSourceEvents, NanosecondRetentionConflictAndSubMillisecondEarliestPresence) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    const Json t_a = Json::array({
        make_turn("alice", "nano conflict check", "s-nano", 0, {"alice"},
                  "2026-06-01T02:00:00.123456781Z", "source_time"),
    });
    const Json t_b = Json::array({
        make_turn("alice", "nano conflict check", "s-nano", 0, {"alice"},
                  "2026-06-01T02:00:00.123456789Z", "source_time"),
    });
    const auto saved = retain_shared_source_event(
        *adapter, kTenant, "k-nano-conflict", {"alice"}, t_a.dump(),
        "2026-06-01T02:00:00.123456781Z", kEpoch);
    EXPECT_EQ(saved.outcome, "accepted");
    // Same key with .123456781Z vs .123456789Z must produce EventConflict (no rounding!).
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "k-nano-conflict", {"alice"}, t_b.dump(),
                     "2026-06-01T02:00:00.123456789Z", kEpoch),
                 EventConflict);

    // Earliest presence selection over mixed-width & submillisecond turns in one engram:
    // ".5Z" and "Z" in the same second MUST pick "Z" (earliest), NOT ".5Z"!
    const Json mixed_widths = Json::array({
        make_turn("alice", "half second", "s-mix", 0, {"alice", "bob"},
                  "2026-06-01T02:00:00.5Z", "source_time"),
        make_turn("alice", "whole second", "s-mix", 1, {"alice", "bob"},
                  "2026-06-01T02:00:00Z", "source_time"),
    });
    const auto mix_res = retain_shared_source_event(
        *adapter, kTenant, "k-mix-pres", {"alice", "bob"}, mixed_widths.dump(),
        "2026-06-01T02:00:01Z", kEpoch, true, "alice");
    ASSERT_EQ(mix_res.engram_refs.size(), 1u);
    const std::string pres_ts = text_cell(
        conn,
        "SELECT observed_at FROM cognizer_presence_log WHERE cognizer_id='bob' AND engram_id=?1",
        mix_res.engram_refs[0]);
    EXPECT_EQ(pres_ts, "2026-06-01T02:00:00Z");

    // 9-digit nanosecond & year-9999 as_of resolve_source_units.
    const std::string& nano_cid = saved.unit_content_ids.at(0);
    EXPECT_TRUE(resolve_source_units(
                    *adapter, frontier, kTenant, "alice", {nano_cid},
                    "2026-06-01T02:00:00.123456789Z")
                    .at(nano_cid)
                    .has_value());
    EXPECT_TRUE(resolve_source_units(
                    *adapter, frontier, kTenant, "alice", {nano_cid},
                    "9999-12-31T23:59:59.5Z")
                    .at(nano_cid)
                    .has_value());
}

TEST(SharedSourceEvents, Contract0042LegacyV1RetryStrictV2AndHolderCutoffs) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    // 1. Control byte rejection on new v2 writes.
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "k-ctrl-lf", {"alice", "bob\n"},
                     Json::array({make_turn("alice", "bad", "s0", 0, {"alice", "bob\n"},
                                            "2026-06-01T00:00:00Z", "source_time")})
                         .dump(),
                     "2026-06-01T00:00:00Z", kEpoch),
                 std::invalid_argument);
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "k-ctrl-del", {"alice"},
                     Json::array({make_turn("alice", "bad", "s0", 0, {"alice"},
                                            "2026-06-01T00:00:00Z", "source_time")})
                         .dump(),
                     "2026-06-01T00:00:00Z", kEpoch, false, std::string("alice\x7f")),
                 std::invalid_argument);
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "k-ctrl-nul", {"alice"},
                     Json::array({make_turn("alice", "bad", "s0", 0, {"alice"},
                                            "2026-06-01T00:00:00Z", "source_time")})
                         .dump(),
                     "2026-06-01T00:00:00Z", kEpoch, false, std::string("alice\0x", 7)),
                 std::invalid_argument);

    // 2. Group expansion + advance_holder_cutoff + use_holder_cutoff + monotonic cutoffs.
    frontier.record_group_membership(kTenant, "alice", "team", "2026-06-01T00:00:00Z", conn);
    frontier.record_group_membership(kTenant, "bob", "team", "2026-06-01T00:00:00Z", conn);
    const std::string grp_turns = Json::array({
        make_turn("alice", "group turn at june 10", "s-grp", 0, {"group:team"},
                  "2026-06-10T00:00:00Z", "source_time"),
    }).dump();
    const auto grp_res = retain_shared_source_event(
        *adapter, kTenant, "k-0042-grp", {"alice", "bob"}, grp_turns,
        "2026-06-05T00:00:00Z", kEpoch, false, "alice", /*advance_holder_cutoff=*/true);
    EXPECT_EQ(grp_res.outcome, "accepted");
    EXPECT_EQ(grp_res.resolved_audience, (std::vector<std::string>{"alice", "bob"}));
    EXPECT_EQ(text_cell(conn, "SELECT CAST(receipt_version AS TEXT) FROM shared_source_events WHERE event_key=?1", "k-0042-grp"), "2");
    EXPECT_EQ(text_cell(conn, "SELECT resolved_audience_json FROM shared_source_events WHERE event_key=?1", "k-0042-grp"),
              R"(["alice","bob"])");
    EXPECT_EQ(text_cell(conn, "SELECT cutoff_ts FROM holder_read_cutoffs WHERE tenant_id='default' AND holder_id=?1", "alice"),
              "2026-06-10T00:00:00Z");
    EXPECT_EQ(text_cell(conn, "SELECT cutoff_ts FROM holder_read_cutoffs WHERE tenant_id='default' AND holder_id=?1", "bob"),
              "2026-06-10T00:00:00Z");

    // Earlier as_of=2026-06-01 hides the turn by default (use_holder_cutoff=false),
    // while use_holder_cutoff=true clamps effective_as_of up to cutoff_ts (2026-06-10).
    const std::string& grp_cid = grp_res.unit_content_ids.at(0);
    EXPECT_FALSE(resolve_source_units(
                     *adapter, frontier, kTenant, "bob", {grp_cid},
                     "2026-06-01T00:00:00Z", /*use_holder_cutoff=*/false)
                     .at(grp_cid)
                     .has_value());
    EXPECT_TRUE(resolve_source_units(
                    *adapter, frontier, kTenant, "bob", {grp_cid},
                    "2026-06-01T00:00:00Z", /*use_holder_cutoff=*/true)
                    .at(grp_cid)
                    .has_value());

    // Monotonicity: earlier turn does NOT regress alice's cutoff; advance_holder_cutoff=false leaves cutoffs alone.
    const std::string early_turns = Json::array({
        make_turn("alice", "earlier alice turn", "s-early", 0, {"alice"},
                  "2026-06-03T00:00:00Z", "source_time"),
    }).dump();
    (void)retain_shared_source_event(
        *adapter, kTenant, "k-0042-early", {"alice"}, early_turns,
        "2026-06-03T00:00:00Z", kEpoch, false, "alice", /*advance_holder_cutoff=*/true);
    EXPECT_EQ(text_cell(conn, "SELECT cutoff_ts FROM holder_read_cutoffs WHERE tenant_id='default' AND holder_id=?1", "alice"),
              "2026-06-10T00:00:00Z");

    // 3. Simulated legacy receipt_version=1 (60d6c19c timezone-less observed_at + empty resolved_audience_json).
    const Json raw_legacy_turn = Json::array({
        make_turn("alice", "legacy pre-0042 turn", "s-leg-r1", 0, {"alice", "bob"},
                  "2026-05-20T14:30:00", "source_time"),
    });
    const Json legacy_sha_doc = {
        {"allow_observer_only", false},
        {"created_at", "2026-05-20T14:35:00Z"},
        {"epoch_iso", kEpoch},
        {"turns", raw_legacy_turn},
    };
    const std::string legacy_sha = crypto::sha256_hex(legacy_sha_doc.dump());
    {
        conn.exec(
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
            "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
            "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) "
            "VALUES('eng-leg-v1','default','user_provided','store','standard','internal',"
            "'src-leg-v1','source_turns','1','1',0,'[]',1,'h-leg-v1','audit_retain','2026-05-20T14:35:00Z');"
            "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
            "audience_json,turn_index,observed_at,provenance,content_id) "
            "VALUES('default','eng-leg-v1','c0','alice','s-leg-r1','[\"alice\",\"bob\"]',0,"
            "'2026-05-20T14:30:00','source_time','c-leg-id-1');");
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,seq,created_at,resolved_audience_json,receipt_version"
            ") VALUES('default','k-leg-v1',?1,'[\"eng-leg-v1\"]','[\"c-leg-id-1\"]',1,1,2,99,"
            "'2026-05-20T14:35:00Z','[]',1)");
        ins.bind(legacy_sha);
        ins.step_done();
    }
    const auto leg_replay = retain_shared_source_event(
        *adapter, kTenant, "k-leg-v1", {"alice", "bob", "carol"},
        raw_legacy_turn.dump(), "2026-05-20T14:35:00Z", kEpoch, false, "alice", false);
    EXPECT_EQ(leg_replay.outcome, "idempotent");
    EXPECT_EQ(leg_replay.resolved_audience, (std::vector<std::string>{"alice", "bob"}));
    EXPECT_THROW((void)retain_shared_source_event(
                     *adapter, kTenant, "k-leg-v1", {"alice", "bob", "carol"},
                     raw_legacy_turn.dump(), "2026-05-20T14:35:00Z", kEpoch, false, "carol", false),
                 std::invalid_argument);

    // 4. Simulated Actio R1 receipt_version=1 with 6-digit microsecond-truncated UTC fingerprint ("v2:"+sha)
    //    matched when replaying full-precision input (.5Z or 9-digit).
    const Json r1_norm_turn = Json::array({
        make_turn("carol", "actio r1 retry turn", "s-r1", 0, {"carol"},
                  "2026-06-15T01:02:03.500000Z", "source_time"),
    });
    const Json r1_sha_doc = {
        {"allow_observer_only", false},
        {"created_at", "2026-06-15T01:02:03.500000Z"},
        {"epoch_iso", kEpoch},
        {"turns", r1_norm_turn},
    };
    const std::string r1_sha = "v2:" + crypto::sha256_hex(r1_sha_doc.dump());
    {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,seq,created_at,resolved_audience_json,receipt_version"
            ") VALUES('default','k-actio-r1',?1,'[]','[]',1,1,1,100,"
            "'2026-06-15T01:02:03.5Z','[\"carol\"]',1)");
        ins.bind(r1_sha);
        ins.step_done();
    }
    const Json r1_retry_turn = Json::array({
        make_turn("carol", "actio r1 retry turn", "s-r1", 0, {"carol"},
                  "2026-06-15T01:02:03.5Z", "source_time"),
    });
    const auto r1_replay = retain_shared_source_event(
        *adapter, kTenant, "k-actio-r1", {"carol"},
        r1_retry_turn.dump(), "2026-06-15T01:02:03.5Z", kEpoch, false, "carol",
        /*advance_holder_cutoff=*/true);
    EXPECT_EQ(r1_replay.outcome, "idempotent");
    EXPECT_EQ(r1_replay.resolved_audience, (std::vector<std::string>{"carol"}));
    EXPECT_EQ(text_cell(conn, "SELECT cutoff_ts FROM holder_read_cutoffs WHERE tenant_id='default' AND holder_id=?1", "carol"),
              "2026-06-15T01:02:03.5Z");
}

TEST(SharedSourceEvents, DuplicateOffsetAndUtcCanonicalSharesPrefixAndIgnoresCorruptOtherRow) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    const std::string t1 = Json::array({
        make_turn("alice", "shared prefix line", "s-pfx", 0, {"alice"},
                  "2026-06-01T02:00:00+02:00", "source_time"),
    }).dump();
    const std::string t2 = Json::array({
        make_turn("alice", "shared prefix line", "s-pfx", 0, {"alice"},
                  "2026-06-01T00:00:00Z", "source_time"),
    }).dump();
    const auto r1 = retain_shared_source_event(
        *adapter, kTenant, "k-pfx-1", {"alice"}, t1, "2026-06-01T03:00:00Z", kEpoch);
    const auto r2 = retain_shared_source_event(
        *adapter, kTenant, "k-pfx-2", {"alice"}, t2, "2026-06-01T03:00:01Z", kEpoch);
    ASSERT_EQ(r1.unit_content_ids.size(), 1u);
    ASSERT_EQ(r2.unit_content_ids.size(), 1u);
    EXPECT_EQ(r1.unit_content_ids[0], r2.unit_content_ids[0]);

    // Unrelated garbled engram + source_unit_meta row must not break indexed prefix/exact lookup.
    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
        "VALUES('eng-garbled','default','user_provided','store','standard','internal',"
        "'garb','source_turns','1','1',0,'[]',1,'h-garb','audit_retain',X'6e6f74206a736f6e','2026-06-01T00:00:00Z');"
        "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
        "audience_json,turn_index,observed_at,provenance,content_id) "
        "VALUES('default','eng-garbled','c0','mallory','s-g','[\"mallory\"]',0,"
        "'2026-06-01T00:00:00Z','source_time','not-hex');");

    const std::string pfx12 = r1.unit_content_ids[0].substr(0, 12);
    const auto resolved = resolve_source_units(
        *adapter, frontier, kTenant, "alice", {pfx12}, "2026-06-02T00:00:00Z");
    ASSERT_TRUE(resolved.at(pfx12).has_value());
    EXPECT_EQ(resolved.at(pfx12)->content_id, r1.unit_content_ids[0]);
    EXPECT_EQ(resolved.at(pfx12)->text, "shared prefix line");
}

TEST(SharedSourceEvents, Schema40ArchivedV3EscapedNulTurnZeroDecodesAndBackfillsBothTurns) {
    const TempDir tmp;
    const std::string db_path = (tmp.path() / "s40_nul.db").string();
    const std::string payload =
        "@starling/source-turn-v3 {\"speaker\":\"alice\",\"text\":\"zero\\u0000nul\",\"audience\":[\"alice\",\"bob\"],\"session_id\":\"s-nul\",\"turn_index\":0,\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-05-20T14:30:00\"}\n"
        "@starling/source-turn-v3 {\"speaker\":\"bob\",\"text\":\"clean second turn\",\"audience\":[\"alice\",\"bob\"],\"session_id\":\"s-nul\",\"turn_index\":1,\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-05-20T14:31:00\"}";
    const std::string nul_text("zero\0nul", 8);
    const std::string exp_c0 = retrieval::legacy_raw_source_unit_content_id(
        "s-nul", 0, "alice", nul_text, {"alice", "bob"}, "2026-05-20T14:30:00", "source_time");
    const std::string exp_c1 = retrieval::legacy_raw_source_unit_content_id(
        "s-nul", 1, "bob", "clean second turn", {"alice", "bob"}, "2026-05-20T14:31:00", "source_time");

    {
        auto rw = persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();
        persistence::Stmt eng_ins(
            conn.raw(),
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
            "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
            "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
            "VALUES('eng-s40-nul','default','user_provided','store','standard','internal',"
            "'s40-nul','source_turns','1','1',0,'[]',1,'h-s40-nul','audit_retain',?1,'2026-05-20T14:35:00Z')");
        sqlite3_bind_blob(eng_ins.raw(), 1, payload.data(), static_cast<int>(payload.size()), SQLITE_TRANSIENT);
        eng_ins.step_done();
        conn.exec(
            "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
            "audience_json,turn_index,observed_at,provenance,content_id) VALUES"
            "('default','eng-s40-nul','c0','alice','s-nul','[\"alice\",\"bob\"]',0,'2026-05-20T14:30:00','source_time',''),"
            "('default','eng-s40-nul','c1','bob','s-nul','[\"alice\",\"bob\"]',1,'2026-05-20T14:31:00','source_time','');");
        cognizer::KnowledgeFrontier frontier(*rw);
        frontier.record_presence_from_statement(
            kTenant, {"alice", "bob"}, "eng-s40-nul", "2026-05-20T14:30:00Z", conn);

        // Strip DB back to schema 40 shape.
        conn.exec(
            "DROP TABLE shared_source_events;"
            "DROP TABLE holder_read_cutoffs;"
            "DROP TABLE commitment_transitions;"
            "DROP TABLE source_unit_backfill_unresolved;"
            "DROP TABLE zvec_vectors;"
            "ALTER TABLE statements DROP COLUMN audience_authoritative;"
            "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
            "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
            "DROP INDEX IF EXISTS idx_source_unit_meta_content_id;"
            "ALTER TABLE source_unit_meta DROP COLUMN content_id;"
            "ALTER TABLE events DROP COLUMN audience_json;"
            "DELETE FROM migration_data_state WHERE name='backfill_source_content_ids_v1';"
            "DELETE FROM schema_migrations WHERE version >= 41;");
        rw->close();
    }

    // 1. Read-only on schema 40 decodes BOTH turn 0 (with escaped \u0000) and turn 1 cleanly.
    {
        auto ro = persistence::SqliteAdapter::open_read_only(
            db_path, persistence::ReadOnlyFreeze::Frozen);
        cognizer::KnowledgeFrontier frontier(*ro);
        const auto res = resolve_source_units(
            *ro, frontier, kTenant, "bob", {exp_c0, exp_c1}, "2026-05-21T00:00:00Z");
        ASSERT_TRUE(res.at(exp_c0).has_value());
        EXPECT_EQ(res.at(exp_c0)->text, nul_text);
        ASSERT_TRUE(res.at(exp_c1).has_value());
        EXPECT_EQ(res.at(exp_c1)->text, "clean second turn");
        ro->close();
    }

    // 2. Migrated read-write mode backfills both content_ids with zero unresolved rows.
    {
        auto rw = persistence::SqliteAdapter::open(db_path);
        auto& conn = rw->connection();
        EXPECT_EQ(text_cell(conn, "SELECT content_id FROM source_unit_meta WHERE engram_ref='eng-s40-nul' AND clause_id=?1", "c0"), exp_c0);
        EXPECT_EQ(text_cell(conn, "SELECT content_id FROM source_unit_meta WHERE engram_ref='eng-s40-nul' AND clause_id=?1", "c1"), exp_c1);
        EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM source_unit_backfill_unresolved"), 0);
        rw->close();
    }
}

TEST(SharedSourceEvents, GroupBackdatingIdempotencyV1ZeroFractionPreexpandedAndSessionNul) {
    // 1. P1 #5: Unchanged group:* retry after backdating Cy into group returns idempotent with original [Ann, Bo],
    //    while Cy is rejected by required_holder and changing to group:other raises EventConflict!
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "ann", "crew", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "crew", "2026-06-01T00:00:00Z", conn);

        const std::string grp_turns = Json::array({
            make_turn("ann", "crew check", "s-gb", 0, {"group:crew"},
                      "2026-06-10T00:00:00Z", "source_time"),
        }).dump();
        const auto first = retain_shared_source_event(
            *adapter, kTenant, "k-grp-back", {"ann", "bo", "cy"}, grp_turns,
            "2026-06-10T00:00:00Z", kEpoch, false, "ann", true);
        EXPECT_EQ(first.outcome, "accepted");
        EXPECT_EQ(first.resolved_audience, (std::vector<std::string>{"ann", "bo"}));

        // Backdate Cy joining crew BEFORE 2026-06-10.
        frontier.record_group_membership(kTenant, "cy", "crew", "2026-06-01T00:00:00Z", conn);

        const auto replay_ann = retain_shared_source_event(
            *adapter, kTenant, "k-grp-back", {"ann", "bo", "cy"}, grp_turns,
            "2026-06-10T00:00:00Z", kEpoch, false, "ann", true);
        EXPECT_EQ(replay_ann.outcome, "idempotent");
        EXPECT_EQ(replay_ann.resolved_audience, (std::vector<std::string>{"ann", "bo"}));
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-grp-back", {"ann", "bo", "cy"}, grp_turns,
                         "2026-06-10T00:00:00Z", kEpoch, false, "cy", true),
                     std::invalid_argument);
        const std::string other_turns = Json::array({
            make_turn("ann", "crew check", "s-gb", 0, {"group:other"},
                      "2026-06-10T00:00:00Z", "source_time"),
        }).dump();
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-grp-back", {"ann", "bo", "cy"}, other_turns,
                         "2026-06-10T00:00:00Z", kEpoch, false, "ann", true),
                     EventConflict);

        // Simulated v1 committed-audience fallback (receipt_version=1, request_sha256='', committed audience [ann, bo]).
        conn.exec(
            "UPDATE shared_source_events "
            "   SET receipt_version=1, request_sha256='', resolved_audience_json='' "
            " WHERE event_key='k-grp-back'");
        const auto v1_replay = retain_shared_source_event(
            *adapter, kTenant, "k-grp-back", {"ann", "bo", "cy"}, grp_turns,
            "2026-06-10T00:00:00Z", kEpoch, false, "ann", false);
        EXPECT_EQ(v1_replay.outcome, "idempotent");
        EXPECT_EQ(v1_replay.resolved_audience, (std::vector<std::string>{"ann", "bo"}));
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-grp-back", {"ann", "bo", "cy"}, grp_turns,
                         "2026-06-10T00:00:00Z", kEpoch, false, "cy", false),
                     std::invalid_argument);
    }

    // 2. P1 #6: Actio exact v1 probe — whole-second created_at & epoch_iso, turn observed_at ending in .000000Z,
    //    retried with .0Z -> must be idempotent (never EventConflict).
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        const Json norm_turns = Json::array({
            make_turn("ann", "zero fraction probe", "s-zf", 0, {"ann"},
                      "2026-06-15T01:02:03.000000Z", "source_time"),
        });
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-15T01:02:03.000000Z"},
            {"epoch_iso", "2026-01-01T00:00:00.000000Z"},
            {"turns", norm_turns},
        };
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,seq,created_at,resolved_audience_json,receipt_version,request_sha256"
            ") VALUES('default','k-v1-zero',?1,'[]','[]',1,1,1,1,"
            "'2026-06-15T01:02:03Z','[\"ann\"]',1,'')");
        ins.bind("v2:" + crypto::sha256_hex(sha_doc.dump()));
        ins.step_done();

        const Json retry_turns = Json::array({
            make_turn("ann", "zero fraction probe", "s-zf", 0, {"ann"},
                      "2026-06-15T01:02:03.0Z", "source_time"),
        });
        const auto replay = retain_shared_source_event(
            *adapter, kTenant, "k-v1-zero", {"ann"}, retry_turns.dump(),
            "2026-06-15T01:02:03Z", "2026-01-01T00:00:00Z", false, "ann", false);
        EXPECT_EQ(replay.outcome, "idempotent");
        EXPECT_EQ(replay.resolved_audience, (std::vector<std::string>{"ann"}));
    }

    // 3. P1 #7: Pre-expanded source turns entry point rejects any residual group:* token instead of expanding twice.
    {
        auto adapter = make_adapter();
        const std::string pre_bad = Json::array({
            make_turn("ann", "residual group", "s-pre", 0, {"ann", "group:crew"},
                      "2026-06-10T00:00:00Z", "source_time"),
        }).dump();
        EXPECT_THROW((void)retrieval::retain_preexpanded_source_turns_stats(
                         *adapter, kTenant, {"ann", "bo"}, pre_bad,
                         "2026-06-10T00:00:00Z", false, false, "ann"),
                     std::invalid_argument);
    }

    // 4. P2 #3: Archived v3 decode preserves session_id with embedded NUL ("room\0annex") on schema-40 + backfill.
    {
        const TempDir tmp;
        const std::string db_path = (tmp.path() / "s40_sess_nul.db").string();
        const std::string nul_sess("room\0annex", 10);
        const std::string payload =
            "@starling/source-turn-v3 {\"speaker\":\"ann\",\"text\":\"hello\","
            "\"audience\":[\"ann\"],\"session_id\":\"room\\u0000annex\","
            "\"turn_index\":0,\"provenance\":\"source_time\",\"turn_id\":null,"
            "\"observed_at\":\"2026-05-20T14:30:00\"}";
        const std::string exp_cid = retrieval::legacy_raw_source_unit_content_id(
            nul_sess, 0, "ann", "hello", {"ann"}, "2026-05-20T14:30:00", "source_time");

        {
            auto rw = persistence::SqliteAdapter::open(db_path);
            auto& conn = rw->connection();
            persistence::Stmt eng_ins(
                conn.raw(),
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
                "VALUES('eng-sn','default','user_provided','store','standard','internal',"
                "'sn-1','source_turns','1','1',0,'[]',1,'h-sn','audit_retain',?1,'2026-05-20T14:35:00Z')");
            sqlite3_bind_blob(eng_ins.raw(), 1, payload.data(), static_cast<int>(payload.size()), SQLITE_TRANSIENT);
            eng_ins.step_done();
            persistence::Stmt meta_ins(
                conn.raw(),
                "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
                "audience_json,turn_index,observed_at,provenance,content_id) "
                "VALUES('default','eng-sn','c0','ann',?1,'[\"ann\"]',0,'2026-05-20T14:30:00','source_time','')");
            sqlite3_bind_text(meta_ins.raw(), 1, nul_sess.data(), static_cast<int>(nul_sess.size()), SQLITE_TRANSIENT);
            meta_ins.step_done();
            cognizer::KnowledgeFrontier(*rw).record_presence_from_statement(
                kTenant, {"ann"}, "eng-sn", "2026-05-20T14:30:00Z", conn);
            conn.exec(
                "DROP TABLE shared_source_events;"
                "DROP TABLE holder_read_cutoffs;"
                "DROP TABLE commitment_transitions;"
                "DROP TABLE source_unit_backfill_unresolved;"
                "DROP TABLE zvec_vectors;"
                "ALTER TABLE statements DROP COLUMN audience_authoritative;"
                "ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance;"
                "ALTER TABLE commitment_triggers DROP COLUMN fired_at;"
                "DROP INDEX IF EXISTS idx_source_unit_meta_content_id;"
                "ALTER TABLE source_unit_meta DROP COLUMN content_id;"
                "ALTER TABLE events DROP COLUMN audience_json;"
                "DELETE FROM migration_data_state WHERE name='backfill_source_content_ids_v1';"
                "DELETE FROM schema_migrations WHERE version >= 41;");
            rw->close();
        }
        {
            auto ro = persistence::SqliteAdapter::open_read_only(
                db_path, persistence::ReadOnlyFreeze::Frozen);
            cognizer::KnowledgeFrontier frontier(*ro);
            const auto res = resolve_source_units(
                *ro, frontier, kTenant, "ann", {exp_cid}, "2026-05-21T00:00:00Z");
            ASSERT_TRUE(res.at(exp_cid).has_value());
            EXPECT_EQ(res.at(exp_cid)->engram_ref, "eng-sn");
            EXPECT_EQ(res.at(exp_cid)->text, "hello");
            ro->close();
        }
        {
            auto rw = persistence::SqliteAdapter::open(db_path);
            EXPECT_EQ(text_cell(rw->connection(),
                                "SELECT content_id FROM source_unit_meta WHERE engram_ref=?1", "eng-sn"),
                      exp_cid);
            EXPECT_EQ(count_rows(rw->connection(), "SELECT COUNT(*) FROM source_unit_backfill_unresolved"), 0);
            rw->close();
        }
    }
}

TEST(SharedSourceEvents, FullAndPrefixIdsSelectIdenticalRepresentativeAndSpaceTimestampAliasMatches) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    // P2 #9 + #10: space-separated imported timestamp ("2026-06-01 00:00:00Z") alias fallback AND
    // deterministic representative selection matching between full canonical ID and unique 12-char prefix.
    const std::string space_ts = "2026-06-01 00:00:00Z";
    const std::string norm_cid = retrieval::source_unit_content_id(
        "s-space", 0, "ann", "imported line", {"ann"}, "2026-06-01T00:00:00Z", "source_time");
    const std::string pfx12 = norm_cid.substr(0, 12);

    const std::string p_z =
        "@starling/source-turn-v3 {\"speaker\":\"ann\",\"text\":\"imported line\","
        "\"audience\":[\"ann\"],\"session_id\":\"s-space\",\"turn_index\":0,"
        "\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-06-01 00:00:00Z\"}";
    const std::string p_a = p_z;

    for (const char* eid : {"eng-z-tie", "eng-a-tie"}) {
        persistence::Stmt eng(
            conn.raw(),
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
            "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
            "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
            "VALUES(?1,'default','user_provided','store','standard','internal',?1,'source_turns','1','1',0,'[]',1,?1,'audit_retain',?2,'2026-06-01T00:00:00Z')");
        eng.bind(eid, p_z);
        eng.step_done();
        persistence::Stmt meta(
            conn.raw(),
            "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
            "audience_json,turn_index,observed_at,provenance,content_id) "
            "VALUES('default',?1,'c0','ann','s-space','[\"ann\"]',0,?2,'source_time','')");
        meta.bind(eid, space_ts);
        meta.step_done();
        frontier.record_presence_from_statement("default", {"ann"}, eid, "2026-06-01T00:00:00Z", conn);
    }

    const auto full_res = resolve_source_units(
        *adapter, frontier, kTenant, "ann", {norm_cid}, "2026-06-02T00:00:00Z");
    const auto pfx_res = resolve_source_units(
        *adapter, frontier, kTenant, "ann", {pfx12}, "2026-06-02T00:00:00Z");
    ASSERT_TRUE(full_res.at(norm_cid).has_value());
    ASSERT_TRUE(pfx_res.at(pfx12).has_value());
    EXPECT_EQ(full_res.at(norm_cid)->engram_ref, pfx_res.at(pfx12)->engram_ref);
    EXPECT_EQ(full_res.at(norm_cid)->engram_ref, "eng-a-tie");
    (void)p_a;
}

TEST(SharedSourceEvents, Round5PerTurnReplayAuthorizationLegacyGroupAndIndexedRanking) {
    // 1. P1 #5: Legacy receipt without request_sha256 on same-session multi-turn group batch
    //    reconstructs per-(session_id, turn_index) audience; unrelated group:other raises EventConflict!
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "ann", "team", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "team", "2026-06-01T00:00:00Z", conn);
        conn.exec(
            "UPDATE cognizer_group_membership SET left_at='2026-06-05T00:00:00Z' "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo';");
        frontier.record_group_membership(kTenant, "di", "team", "2026-06-06T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "ann", "other", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "zoe", "other", "2026-06-01T00:00:00Z", conn);

        const Json orig_turns = Json::array({
            make_turn("ann", "turn zero brief", "s-grp-leg", 0, {"ann", "bo"},
                      "2026-06-02T00:00:00Z", "source_time"),
            make_turn("ann", "turn one brief", "s-grp-leg", 1, {"ann", "di"},
                      "2026-06-10T00:00:00Z", "source_time"),
        });
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-11T00:00:00Z"},
            {"epoch_iso", kEpoch},
            {"turns", orig_turns},
        };
        const std::string leg_sha = crypto::sha256_hex(sha_doc.dump());

        const auto init_res = retain_shared_source_event(
            *adapter, kTenant, "k-leg-multi-grp", {"ann", "bo", "di"}, orig_turns.dump(),
            "2026-06-11T00:00:00Z", kEpoch, false, "ann");
        ASSERT_EQ(init_res.outcome, "accepted");
        // Strip request_sha256 and receipt_version to simulate pre-0043 legacy group receipt.
        conn.exec(
            "UPDATE shared_source_events SET receipt_version=1, resolved_audience_json='', "
            "request_sha256='', payload_sha256='" + leg_sha + "' "
            "WHERE tenant_id='default' AND event_key='k-leg-multi-grp';");

        // Now team has {ann, bo} on T0 and suppose di joined later or team={ann, bo, di} (backdated fix).
        frontier.record_group_membership(kTenant, "di", "team", "2026-06-01T00:00:00Z", conn);
        const Json retry_team = Json::array({
            make_turn("ann", "turn zero brief", "s-grp-leg", 0, {"group:team"},
                      "2026-06-02T00:00:00Z", "source_time"),
            make_turn("ann", "turn one brief", "s-grp-leg", 1, {"group:team"},
                      "2026-06-10T00:00:00Z", "source_time"),
        });
        const auto ok_retry = retain_shared_source_event(
            *adapter, kTenant, "k-leg-multi-grp", {"ann", "bo", "di"}, retry_team.dump(),
            "2026-06-11T00:00:00Z", kEpoch, false, "ann");
        EXPECT_EQ(ok_retry.outcome, "idempotent");
        EXPECT_EQ(ok_retry.resolved_audience, (std::vector<std::string>{"ann", "bo", "di"}));

        // Unrelated group:other ({ann, zoe}) overlaps only on ann, missing bo/di -> must throw EventConflict!
        const Json retry_other = Json::array({
            make_turn("ann", "turn zero brief", "s-grp-leg", 0, {"group:other"},
                      "2026-06-02T00:00:00Z", "source_time"),
            make_turn("ann", "turn one brief", "s-grp-leg", 1, {"group:other"},
                      "2026-06-10T00:00:00Z", "source_time"),
        });
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-leg-multi-grp", {"ann", "bo", "di", "zoe"},
                         retry_other.dump(), "2026-06-11T00:00:00Z", kEpoch, false, "ann"),
                     EventConflict);
    }

    // 2. P1 #6: Replay enforces per-turn required_holder AND allowed_holders (not just union!).
    {
        auto adapter = make_adapter();
        const std::string two_turns = Json::array({
            make_turn("ann", "shared ab", "s-p1-6", 0, {"ann", "bo"},
                      "2026-06-02T00:00:00Z", "source_time"),
            make_turn("ann", "shared ad", "s-p1-6", 1, {"ann", "di"},
                      "2026-06-03T00:00:00Z", "source_time"),
        }).dump();
        const auto r = retain_shared_source_event(
            *adapter, kTenant, "k-p1-6", {"ann", "bo", "di"}, two_turns,
            "2026-06-04T00:00:00Z", kEpoch, false, "ann");
        ASSERT_EQ(r.outcome, "accepted");

        // Replay as 'bo' fails because 'bo' is outside turn 1's audience ["ann","di"].
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-p1-6", {"ann", "bo", "di"}, two_turns,
                         "2026-06-04T00:00:00Z", kEpoch, false, "bo"),
                     std::invalid_argument);

        // Replay as 'ann' with allowed_holders omitting 'di' fails because committed turn 1 has 'di'.
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-p1-6", {"ann", "bo"}, two_turns,
                         "2026-06-04T00:00:00Z", kEpoch, false, "ann"),
                     std::invalid_argument);
    }

    // 3. P2 #5: Mixed-spelling v1 microsecond turns (turn 0 '.000000Z', turn 1 'Z') retry with '.0Z' + 'Z'.
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        const Json stored_turns = Json::array({
            make_turn("ann", "mixed turn 0", "s-mix-v1", 0, {"ann"},
                      "2026-06-15T01:02:03.000000Z", "source_time"),
            make_turn("ann", "mixed turn 1", "s-mix-v1", 1, {"ann"},
                      "2026-06-15T01:02:04Z", "source_time"),
        });
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-15T01:02:05Z"},
            {"epoch_iso", kEpoch},
            {"turns", stored_turns},
        };
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,seq,created_at,resolved_audience_json,receipt_version,request_sha256) "
            "VALUES('default','k-v1-mixed',?1,'[]','[]',1,2,2,1,'2026-06-15T01:02:05Z','[\"ann\"]',1,'')");
        ins.bind("v2:" + crypto::sha256_hex(sha_doc.dump()));
        ins.step_done();

        const Json retry_mixed = Json::array({
            make_turn("ann", "mixed turn 0", "s-mix-v1", 0, {"ann"},
                      "2026-06-15T01:02:03.0Z", "source_time"),
            make_turn("ann", "mixed turn 1", "s-mix-v1", 1, {"ann"},
                      "2026-06-15T01:02:04Z", "source_time"),
        });
        const auto replay = retain_shared_source_event(
            *adapter, kTenant, "k-v1-mixed", {"ann"}, retry_mixed.dump(),
            "2026-06-15T01:02:05Z", kEpoch, false, "ann", false);
        EXPECT_EQ(replay.outcome, "idempotent");
    }

    // 4. P2 #6: Full hash, full+missing batch, and 12-char prefix all pick identical indexed canonical row.
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        const std::string norm_cid = retrieval::source_unit_content_id(
            "s-rank", 0, "ann", "ranked duplicate unit", {"ann"},
            "2026-06-01T00:00:00Z", "source_time");
        const std::string pfx = norm_cid.substr(0, 12);
        const std::string payload =
            "@starling/source-turn-v3 {\"speaker\":\"ann\",\"text\":\"ranked duplicate unit\","
            "\"audience\":[\"ann\"],\"session_id\":\"s-rank\",\"turn_index\":0,"
            "\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-06-01T00:00:00Z\"}";

        auto seed_dup = [&](const char* eid, const char* cid_val) {
            persistence::Stmt eng(
                conn.raw(),
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
                "VALUES(?1,'default','user_provided','store','standard','internal',?1,'source_turns','1','1',0,'[]',1,?1,'audit_retain',?2,'2026-06-01T00:00:00Z')");
            eng.bind(eid, payload);
            eng.step_done();
            persistence::Stmt meta(
                conn.raw(),
                "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
                "audience_json,turn_index,observed_at,provenance,content_id) "
                "VALUES('default',?1,'c0','ann','s-rank','[\"ann\"]',0,'2026-06-01T00:00:00Z','source_time',?2)");
            meta.bind(eid, cid_val);
            meta.step_done();
            frontier.record_presence_from_statement("default", {"ann"}, eid, "2026-06-01T00:00:00Z", conn);
        };
        // Lexicographically earlier unindexed row vs later indexed row -> indexed canonical row must win in ALL modes!
        seed_dup("eng-00-unindexed", "");
        seed_dup("eng-zz-indexed", norm_cid.c_str());

        const auto res_full = resolve_source_units(
            *adapter, frontier, kTenant, "ann", {norm_cid}, "2026-06-02T00:00:00Z");
        const auto res_mixed = resolve_source_units(
            *adapter, frontier, kTenant, "ann", {norm_cid, "nonexistent-unit"}, "2026-06-02T00:00:00Z");
        const auto res_pfx = resolve_source_units(
            *adapter, frontier, kTenant, "ann", {pfx}, "2026-06-02T00:00:00Z");

        ASSERT_TRUE(res_full.at(norm_cid).has_value());
        ASSERT_TRUE(res_mixed.at(norm_cid).has_value());
        ASSERT_TRUE(res_pfx.at(pfx).has_value());
        EXPECT_EQ(res_full.at(norm_cid)->engram_ref, "eng-zz-indexed");
        EXPECT_EQ(res_mixed.at(norm_cid)->engram_ref, "eng-zz-indexed");
        EXPECT_EQ(res_pfx.at(pfx)->engram_ref, "eng-zz-indexed");
    }
}

TEST(SharedSourceEvents, Round6GroupReplayCombosAndDuplicateTurnIndex) {
    // 1. P2 #1: Legacy group identity rejects singleton group:solo={ann} against committed [ann, bo].
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "ann", "solo", "2026-06-01T00:00:00Z", conn);

        const Json orig = Json::array({
            make_turn("ann", "legacy solo check", "s-r6-solo", 0, {"ann", "bo"},
                      "2026-06-02T00:00:00Z", "source_time"),
        });
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-03T00:00:00Z"},
            {"epoch_iso", kEpoch},
            {"turns", orig},
        };
        const std::string leg_sha = crypto::sha256_hex(sha_doc.dump());
        ASSERT_EQ(retain_shared_source_event(
                      *adapter, kTenant, "k-r6-solo", {"ann", "bo"}, orig.dump(),
                      "2026-06-03T00:00:00Z", kEpoch, false, "ann").outcome,
                  "accepted");
        conn.exec(
            "UPDATE shared_source_events SET receipt_version=1, resolved_audience_json='', "
            "request_sha256='', payload_sha256='" + leg_sha + "' "
            "WHERE tenant_id='default' AND event_key='k-r6-solo';");

        const std::string retry_solo = Json::array({
            make_turn("ann", "legacy solo check", "s-r6-solo", 0, {"group:solo"},
                      "2026-06-02T00:00:00Z", "source_time"),
        }).dump();
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-r6-solo", {"ann", "bo"}, retry_solo,
                         "2026-06-03T00:00:00Z", kEpoch, false, "ann"),
                     EventConflict);
    }

    // 2. P2 #2: Fingerprinted v2 group replay validates against committed audiences after backdated
    //    speaker departure instead of rejecting "speaker must be listed in audience".
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "ann", "v2crew", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "v2crew", "2026-06-01T00:00:00Z", conn);

        const std::string v2_turns = Json::array({
            make_turn("ann", "speaker ann check", "s-r6-v2dep", 0, {"group:v2crew"},
                      "2026-06-05T00:00:00Z", "source_time"),
            make_turn("bo", "speaker bo reply", "s-r6-v2dep", 1, {"group:v2crew"},
                      "2026-06-05T00:01:00Z", "source_time"),
        }).dump();
        const auto init = retain_shared_source_event(
            *adapter, kTenant, "k-r6-v2dep", {"ann", "bo"}, v2_turns,
            "2026-06-06T00:00:00Z", kEpoch, false, "ann");
        ASSERT_EQ(init.outcome, "accepted");

        // Backdate speaker ann's departure before 2026-06-05.
        conn.exec(
            "UPDATE cognizer_group_membership SET left_at='2026-06-03T00:00:00Z' "
            "WHERE tenant_id='default' AND group_id='v2crew' AND cognizer_id='ann';");

        const auto replay = retain_shared_source_event(
            *adapter, kTenant, "k-r6-v2dep", {"ann", "bo"}, v2_turns,
            "2026-06-06T00:00:00Z", kEpoch, false, "ann");
        EXPECT_EQ(replay.outcome, "idempotent");
        EXPECT_EQ(replay.resolved_audience, (std::vector<std::string>{"ann", "bo"}));

        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-r6-v2dep", {"ann", "bo", "cy"}, v2_turns,
                         "2026-06-06T00:00:00Z", kEpoch, false, "cy"),
                     std::invalid_argument);
    }

    // 3. P2 #3: Bounded v1 combination search covers >= 7 ambiguous microsecond turns (3^7 = 2187 <= 4096).
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        Json stored_turns = Json::array();
        Json retry_turns = Json::array();
        for (int i = 0; i < 7; ++i) {
            const std::string sec = "0" + std::to_string(i + 1);
            stored_turns.push_back(make_turn(
                "ann", "v1 turn " + std::to_string(i), "s-r6-7t", i, {"ann"},
                "2026-06-15T01:02:" + sec + ".000000Z", "source_time"));
            retry_turns.push_back(make_turn(
                "ann", "v1 turn " + std::to_string(i), "s-r6-7t", i, {"ann"},
                "2026-06-15T01:02:" + sec + ".0Z", "source_time"));
        }
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-15T01:03:00Z"},
            {"epoch_iso", kEpoch},
            {"turns", stored_turns},
        };
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,seq,created_at,resolved_audience_json,receipt_version,request_sha256) "
            "VALUES('default','k-v1-7t',?1,'[]','[]',1,7,7,1,'2026-06-15T01:03:00Z','[\"ann\"]',1,'')");
        ins.bind("v2:" + crypto::sha256_hex(sha_doc.dump()));
        ins.step_done();

        const auto replay = retain_shared_source_event(
            *adapter, kTenant, "k-v1-7t", {"ann"}, retry_turns.dump(),
            "2026-06-15T01:03:00Z", kEpoch, false, "ann", false);
        EXPECT_EQ(replay.outcome, "idempotent");
    }

    // 4. Actio P2 #6: Same-(session_id, turn_index) turns with distinct groups preserve each turn's
    //    committed audience independently of lexicographical engram grouping order.
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "ann", "g_di", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "di", "g_di", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "ann", "g_bo", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "g_bo", "2026-06-01T00:00:00Z", conn);

        // Input order puts [ann, di] first, [ann, bo] second while both use turn_index=0 in s-dup.
        const std::string dup_turns = Json::array({
            make_turn("ann", "msg strictly for di", "s-dup", 0, {"group:g_di"},
                      "2026-06-05T00:00:00Z", "source_time"),
            make_turn("ann", "msg strictly for bo", "s-dup", 0, {"group:g_bo"},
                      "2026-06-05T00:01:00Z", "source_time"),
        }).dump();
        const auto init = retain_shared_source_event(
            *adapter, kTenant, "k-r6-dup", {"ann", "bo", "di"}, dup_turns,
            "2026-06-06T00:00:00Z", kEpoch, false, "ann");
        ASSERT_EQ(init.outcome, "accepted");

        // Backdate ann leaving g_di and compute legacy sha with explicit members in canonical turn order.
        conn.exec(
            "UPDATE cognizer_group_membership SET left_at='2026-06-03T00:00:00Z' "
            "WHERE tenant_id='default' AND group_id='g_di' AND cognizer_id='ann';");

        // v2 replay after backdated speaker departure succeeds as ann, rejects bo (outside g_di turn).
        EXPECT_EQ(retain_shared_source_event(
                      *adapter, kTenant, "k-r6-dup", {"ann", "bo", "di"}, dup_turns,
                      "2026-06-06T00:00:00Z", kEpoch, false, "ann").outcome,
                  "idempotent");
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-r6-dup", {"ann", "bo", "di"}, dup_turns,
                         "2026-06-06T00:00:00Z", kEpoch, false, "bo"),
                     std::invalid_argument);

        // Downgrade to legacy pre-0043 receipt: per-turn speaker+text matching still maps g_di->[ann,di]
        // and g_bo->[ann,bo] despite engram_refs having sorted [ann,bo] before [ann,di]!
        const Json leg_turns = Json::array({
            make_turn("ann", "msg strictly for di", "s-dup", 0, {"ann", "di"},
                      "2026-06-05T00:00:00Z", "source_time"),
            make_turn("ann", "msg strictly for bo", "s-dup", 0, {"ann", "bo"},
                      "2026-06-05T00:01:00Z", "source_time"),
        });
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-06T00:00:00Z"},
            {"epoch_iso", kEpoch},
            {"turns", leg_turns},
        };
        conn.exec(
            "UPDATE shared_source_events SET receipt_version=1, resolved_audience_json='', "
            "request_sha256='', payload_sha256='v2:" + crypto::sha256_hex(sha_doc.dump()) + "' "
            "WHERE tenant_id='default' AND event_key='k-r6-dup';");
        EXPECT_EQ(retain_shared_source_event(
                      *adapter, kTenant, "k-r6-dup", {"ann", "bo", "di"}, dup_turns,
                      "2026-06-06T00:00:00Z", kEpoch, false, "ann").outcome,
                  "idempotent");
    }
}

TEST(SharedSourceEvents, LegacySupersetGroupRejectedAndSameTurnTextDisambiguatedByObservedAtAndTurnId) {
    // 1. P2-1: Authentic v41 -> v44 upgrade with BOTH June 2026 ("history") and 2099 ("simulated")
    //    receipts, pre-existing group:all={ann,bo,di} (recorded before migration 43), and
    //    post-upgrade backdated di added to group:team:
    //    BOTH history and simulated MUST accept group:team (idempotent, ["ann","bo"]) and reject
    //    group:all (EventConflict)!
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "ann", "all", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "all", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "di", "all", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "ann", "team", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "team", "2026-06-01T00:00:00Z", conn);

        struct ReceiptCase {
            const char* key;
            const char* created_ts;
            const char* observed_ts;
        };
        const std::vector<ReceiptCase> cases = {
            {"k-p2-1-hist", "2026-06-03T00:00:00Z", "2026-06-02T00:00:00Z"},
            {"k-p2-1-sim", "2099-06-03T00:00:00Z", "2099-06-02T00:00:00Z"},
        };
        for (const auto& c : cases) {
            const Json orig = Json::array({
                make_turn("ann", "team brief only", std::string("s-") + c.key, 0, {"ann", "bo"},
                          c.observed_ts, "source_time"),
            });
            const Json sha_doc = {
                {"allow_observer_only", false},
                {"created_at", c.created_ts},
                {"epoch_iso", kEpoch},
                {"turns", orig},
            };
            const std::string leg_sha = crypto::sha256_hex(sha_doc.dump());
            ASSERT_EQ(retain_shared_source_event(
                          *adapter, kTenant, c.key, {"ann", "bo", "di"}, orig.dump(),
                          c.created_ts, kEpoch, false, "ann").outcome,
                      "accepted");
            conn.exec(
                "UPDATE shared_source_events SET receipt_version=1, resolved_audience_json='', "
                "request_sha256='', payload_sha256='" + leg_sha + "' "
                "WHERE tenant_id='default' AND event_key='" + std::string(c.key) + "';");
        }

        // Simulate authentic v41 -> v44 upgrade AFTER group:all and group:team pre-existed.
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
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        persistence::MigrationRunner(conn.raw()).migrate_to_latest();

        // Post-upgrade backdated addition of di to group:team (recorded_at > v43.applied_at).
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        frontier.record_group_membership(kTenant, "di", "team", "2026-06-01T00:00:00Z", conn);

        for (const auto& c : cases) {
            const std::string replay_all = Json::array({
                make_turn("ann", "team brief only", std::string("s-") + c.key, 0, {"group:all"},
                          c.observed_ts, "source_time"),
            }).dump();
            EXPECT_THROW((void)retain_shared_source_event(
                             *adapter, kTenant, c.key, {"ann", "bo", "di"}, replay_all,
                             c.created_ts, kEpoch, false, "ann"),
                         EventConflict) << c.key;

            const std::string replay_team = Json::array({
                make_turn("ann", "team brief only", std::string("s-") + c.key, 0, {"group:team"},
                          c.observed_ts, "source_time"),
            }).dump();
            const auto ok_team = retain_shared_source_event(
                *adapter, kTenant, c.key, {"ann", "bo", "di"}, replay_team,
                c.created_ts, kEpoch, false, "ann");
            EXPECT_EQ(ok_team.outcome, "idempotent") << c.key;
            EXPECT_EQ(ok_team.resolved_audience, (std::vector<std::string>{"ann", "bo"})) << c.key;
        }
    }

    // 2. Actio P2-6: Two turns sharing (session_id, turn_index=0, speaker="alice", text="same line")
    //    with different observed_at, turn_id, and group:g1 vs group:g2 (where g2 sorts before g1 in engram_refs),
    //    followed by backdated membership changes -> identical replay returns idempotent with both
    //    original IDs and audiences in order!
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "alice", "g1", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "zoe", "g1", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "alice", "g2", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bob", "g2", "2026-06-01T00:00:00Z", conn);

        Json t0 = make_turn("alice", "same line", "s-same-txt", 0, {"group:g1"},
                            "2026-06-05T00:00:00Z", "source_time");
        t0["turn_id"] = "tid-1";
        Json t1 = make_turn("alice", "same line", "s-same-txt", 0, {"group:g2"},
                            "2026-06-05T00:01:00Z", "source_time");
        t1["turn_id"] = "tid-2";
        const std::string turns_json = Json::array({t0, t1}).dump();

        const auto init = retain_shared_source_event(
            *adapter, kTenant, "k-same-txt", {"alice", "bob", "zoe"}, turns_json,
            "2026-06-06T00:00:00Z", kEpoch, false, "alice");
        ASSERT_EQ(init.outcome, "accepted");
        ASSERT_EQ(init.engram_refs.size(), 2U);
        ASSERT_EQ(init.unit_content_ids.size(), 2U);

        // Backdate membership changes on both g1 and g2.
        conn.exec(
            "UPDATE cognizer_group_membership SET left_at='2026-06-03T00:00:00Z' "
            "WHERE tenant_id='default' AND group_id='g1' AND cognizer_id='zoe';"
            "UPDATE cognizer_group_membership SET left_at='2026-06-03T00:00:00Z' "
            "WHERE tenant_id='default' AND group_id='g2' AND cognizer_id='alice';");

        const auto replay = retain_shared_source_event(
            *adapter, kTenant, "k-same-txt", {"alice", "bob", "zoe"}, turns_json,
            "2026-06-06T00:00:00Z", kEpoch, false, "alice");
        EXPECT_EQ(replay.outcome, "idempotent");
        EXPECT_EQ(replay.engram_refs, init.engram_refs);
        EXPECT_EQ(replay.unit_content_ids, init.unit_content_ids);
        EXPECT_EQ(replay.resolved_audience, (std::vector<std::string>{"alice", "bob", "zoe"}));

        // Legacy receipt replay with same speaker/text disambiguated by observed_at + turn_id:
        // bob is only in t1 (g2), zoe is only in t0 (g1), and only alice is in both turns!
        Json leg0 = make_turn("alice", "same line", "s-same-txt", 0, {"alice", "zoe"},
                              "2026-06-05T00:00:00Z", "source_time");
        leg0["turn_id"] = "tid-1";
        Json leg1 = make_turn("alice", "same line", "s-same-txt", 0, {"alice", "bob"},
                              "2026-06-05T00:01:00Z", "source_time");
        leg1["turn_id"] = "tid-2";
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-06T00:00:00Z"},
            {"epoch_iso", kEpoch},
            {"turns", Json::array({leg0, leg1})},
        };
        conn.exec(
            "UPDATE shared_source_events SET receipt_version=1, resolved_audience_json='', "
            "request_sha256='', payload_sha256='v2:" + crypto::sha256_hex(sha_doc.dump()) + "' "
            "WHERE tenant_id='default' AND event_key='k-same-txt';");
        const auto leg_replay = retain_shared_source_event(
            *adapter, kTenant, "k-same-txt", {"alice", "bob", "zoe"}, turns_json,
            "2026-06-06T00:00:00Z", kEpoch, false, "alice");
        EXPECT_EQ(leg_replay.outcome, "idempotent");
        EXPECT_EQ(leg_replay.engram_refs, init.engram_refs);
        EXPECT_EQ(leg_replay.unit_content_ids, init.unit_content_ids);
        EXPECT_EQ(leg_replay.resolved_audience, (std::vector<std::string>{"alice", "bob", "zoe"}));
    }
}

TEST(SharedSourceEvents, PreMigrationDistinctSecondBackdateBoRejoinAndLegacyV1ReplayOnly) {
    // 1. P2-1: Pre-migration distinct-second backdated di in group:team is accepted via
    //    bus_events wall-clock receipt timestamp; post-upgrade Bo leave June 7 + rejoin June 8
    //    does NOT inflate max_comm_rec_key for a June 3 turn; pre-existing group:all stays rejected!
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_group_membership(kTenant, "ann", "all", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "all", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "di", "all", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "ann", "team", "2026-06-01T00:00:00Z", conn);
        frontier.record_group_membership(kTenant, "bo", "team", "2026-06-01T00:00:00Z", conn);

        const Json orig_turns = Json::array({
            make_turn("ann", "june3 team brief", "s-p21-r8", 0, {"ann", "bo"},
                      "2026-06-03T00:00:00Z", "source_time"),
        });
        const Json sha_doc = {
            {"allow_observer_only", false},
            {"created_at", "2026-06-03T00:00:00Z"},
            {"epoch_iso", kEpoch},
            {"turns", orig_turns},
        };
        const std::string leg_sha = crypto::sha256_hex(sha_doc.dump());
        const auto init = retain_shared_source_event(
            *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, orig_turns.dump(),
            "2026-06-03T00:00:00Z", kEpoch, false, "ann");
        ASSERT_EQ(init.outcome, "accepted");
        ASSERT_EQ(init.engram_refs.size(), 1U);

        // Pin deterministic wall-clock timeline BEFORE v43 migration:
        //   10:00:00.100Z : initial group:all={ann,bo,di} and group:team={ann,bo} recorded
        //   10:00:00Z     : evidence.appended wall-clock commit (upper bound 10:00:00.999999999Z)
        //   10:00:01.200Z : di backdated into group:team (distinct later second BEFORE v43)
        //   10:00:05.000Z : v43 migration applied
        //   10:00:08.000Z : Bo leaves June 7 & rejoins June 8 (after di was backdated!)
        conn.exec(
            "UPDATE cognizer_group_membership SET recorded_at='2026-06-03T10:00:00.100000000Z' "
            "WHERE tenant_id='default';"
            "UPDATE shared_source_events SET receipt_version=1, resolved_audience_json='', "
            "request_sha256='', payload_sha256='" + leg_sha + "' "
            "WHERE tenant_id='default' AND event_key='k-p21-premig';"
            "UPDATE schema_migrations SET applied_at='2026-06-03T10:00:05.000000000Z' WHERE version=43;");
        {
            persistence::Stmt bu(
                conn.raw(),
                "UPDATE bus_events SET created_at='2026-06-03T10:00:00Z' "
                "WHERE tenant_id='default' AND event_type='evidence.appended' AND primary_id=?1");
            bu.bind(init.engram_refs[0]);
            bu.step_done();
        }
        frontier.record_group_membership(kTenant, "di", "team", "2026-06-01T00:00:00Z", conn);
        conn.exec(
            "UPDATE cognizer_group_membership SET recorded_at='2026-06-03T10:00:01.200000000Z' "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='di';");

        // Pre-migration distinct-second backdated di in group:team is accepted!
        const std::string replay_team = Json::array({
            make_turn("ann", "june3 team brief", "s-p21-r8", 0, {"group:team"},
                      "2026-06-03T00:00:00Z", "source_time"),
        }).dump();
        const auto ok_premig = retain_shared_source_event(
            *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, replay_team,
            "2026-06-03T00:00:00Z", kEpoch, false, "ann");
        EXPECT_EQ(ok_premig.outcome, "idempotent");
        EXPECT_EQ(ok_premig.resolved_audience, (std::vector<std::string>{"ann", "bo"}));

        // Pre-existing group:all (same wall-clock second before receipt commit) stays rejected!
        const std::string replay_all = Json::array({
            make_turn("ann", "june3 team brief", "s-p21-r8", 0, {"group:all"},
                      "2026-06-03T00:00:00Z", "source_time"),
        }).dump();
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, replay_all,
                         "2026-06-03T00:00:00Z", kEpoch, false, "ann"),
                     EventConflict);

        // Post-upgrade Bo leaves June 7 and rejoins June 8 AFTER di was backdated:
        // June 8 rejoin does NOT cover June 3 so max_comm_rec_key stays at 10:00:00.100Z!
        conn.exec(
            "UPDATE cognizer_group_membership SET left_at='2026-06-07T00:00:00Z' "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo' "
            "  AND joined_at='2026-06-01T00:00:00Z';");
        frontier.record_group_membership(kTenant, "bo", "team", "2026-06-08T00:00:00Z", conn);
        conn.exec(
            "UPDATE cognizer_group_membership SET recorded_at='2026-06-03T10:00:08.000000000Z' "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo' "
            "  AND joined_at='2026-06-08T00:00:00Z';");

        const auto ok_after_rejoin = retain_shared_source_event(
            *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, replay_team,
            "2026-06-03T00:00:00Z", kEpoch, false, "ann");
        EXPECT_EQ(ok_after_rejoin.outcome, "idempotent");
        EXPECT_EQ(ok_after_rejoin.resolved_audience, (std::vector<std::string>{"ann", "bo"}));

        // Round 9 Finding #1: Recording a second OVERLAPPING covering interval for Bo
        // (joined June 2 while June 1 is still open) AFTER Di's backdated June 1 addition
        // must NOT inflate max_comm_rec_key (per-member min_covering stays at 10:00:00.100Z)!
        conn.exec(
            "UPDATE cognizer_group_membership SET left_at=NULL "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo' "
            "  AND joined_at='2026-06-01T00:00:00Z';");
        frontier.record_group_membership(kTenant, "bo", "team", "2026-06-02T00:00:00Z", conn);
        conn.exec(
            "UPDATE cognizer_group_membership SET recorded_at='2026-06-03T10:00:09.000000000Z' "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo' "
            "  AND joined_at='2026-06-02T00:00:00Z';");

        const auto ok_after_overlap = retain_shared_source_event(
            *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, replay_team,
            "2026-06-03T00:00:00Z", kEpoch, false, "ann");
        EXPECT_EQ(ok_after_overlap.outcome, "idempotent");
        EXPECT_EQ(ok_after_overlap.resolved_audience, (std::vector<std::string>{"ann", "bo"}));
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, replay_all,
                         "2026-06-03T00:00:00Z", kEpoch, false, "ann"),
                     EventConflict);

        // Round 10 P2 #1: Closing Bo's June 1 interval retroactively at June 2 and rejoining
        // at June 3 (recorded AFTER Di's backdated June 1 addition) must still pick Bo's
        // earliest joined<=June 3 recorded_at (10:00:00.100Z) so group:team replays idempotently
        // while pre-existing group:all stays rejected!
        conn.exec(
            "DELETE FROM cognizer_group_membership "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo' "
            "  AND joined_at IN ('2026-06-02T00:00:00Z', '2026-06-08T00:00:00Z');"
            "UPDATE cognizer_group_membership SET left_at='2026-06-02T00:00:00Z' "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo' "
            "  AND joined_at='2026-06-01T00:00:00Z';");
        frontier.record_group_membership(kTenant, "bo", "team", "2026-06-03T00:00:00Z", conn);
        conn.exec(
            "UPDATE cognizer_group_membership SET recorded_at='2026-06-03T10:00:10.000000000Z' "
            "WHERE tenant_id='default' AND group_id='team' AND cognizer_id='bo' "
            "  AND joined_at='2026-06-03T00:00:00Z';");

        const auto ok_after_close_rejoin = retain_shared_source_event(
            *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, replay_team,
            "2026-06-03T00:00:00Z", kEpoch, false, "ann");
        EXPECT_EQ(ok_after_close_rejoin.outcome, "idempotent");
        EXPECT_EQ(ok_after_close_rejoin.resolved_audience, (std::vector<std::string>{"ann", "bo"}));
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-p21-premig", {"ann", "bo", "di"}, replay_all,
                         "2026-06-03T00:00:00Z", kEpoch, false, "ann"),
                     EventConflict);
    }

    // 2. legacy_v1_replay_only=true: matches v1 receipt, rejects missing key (no write),
    //    and rejects fresh v2 receipt even on identical payload!
    {
        auto adapter = make_adapter();
        auto& conn = adapter->connection();
        const std::string turns = Json::array({
            make_turn("alice", "v1 replay gate check", "s-v1-gate", 0, {"alice"},
                      "2026-06-10T00:00:00Z", "source_time"),
        }).dump();

        // Missing key -> EventConflict and zero rows inserted.
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-missing-v1", {"alice"}, turns,
                         "2026-06-10T00:00:00Z", kEpoch, false, "alice", false,
                         /*legacy_v1_replay_only=*/true),
                     EventConflict);
        EXPECT_EQ(count_rows(conn, "SELECT COUNT(*) FROM shared_source_events WHERE event_key='k-missing-v1'"), 0);

        // Fresh v2 receipt -> legacy_v1_replay_only rejects with EventConflict.
        const auto fresh_v2 = retain_shared_source_event(
            *adapter, kTenant, "k-fresh-v2", {"alice"}, turns,
            "2026-06-10T00:00:00Z", kEpoch, false, "alice", false,
            /*legacy_v1_replay_only=*/false);
        ASSERT_EQ(fresh_v2.outcome, "accepted");
        EXPECT_THROW((void)retain_shared_source_event(
                         *adapter, kTenant, "k-fresh-v2", {"alice"}, turns,
                         "2026-06-10T00:00:00Z", kEpoch, false, "alice", false,
                         /*legacy_v1_replay_only=*/true),
                     EventConflict);

        // Downgrade receipt to legacy v1 (receipt_version=1, request_sha256='') -> succeeds idempotently!
        conn.exec(
            "UPDATE shared_source_events SET receipt_version=1, request_sha256='' "
            "WHERE tenant_id='default' AND event_key='k-fresh-v2';");
        const auto ok_v1 = retain_shared_source_event(
            *adapter, kTenant, "k-fresh-v2", {"alice"}, turns,
            "2026-06-10T00:00:00Z", kEpoch, false, "alice", false,
            /*legacy_v1_replay_only=*/true);
        EXPECT_EQ(ok_v1.outcome, "idempotent");
        EXPECT_EQ(ok_v1.resolved_audience, (std::vector<std::string>{"alice"}));
    }
}

}  // namespace starling::memoryops
