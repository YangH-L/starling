// sub-project B phase 1 Task 1.2: PerceptionReconstructor —— 扫描租户全部 OCCURRED
// 事件,重建场景级在场时间线,按物理见证者把结果 location 写入 perception_state。
// seed_event 直接种 statements(modality='occurred')行(镜像 test_episodic_event_store.cpp
// 的 seed_occurred 26 列布局)+ EpisodicEventStore::upsert 一条 episodic_events 行。
#include "starling/cognizer/perception_reconstructor.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/store/episodic_event_store.hpp"
#include "starling/store/perception_state_store.hpp"
#include "starling/tom/mentalizing.hpp"

#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <memory>
#include <string>

using starling::cognizer::PerceptionReconstructor;
using starling::store::PerceptionStateStore;

namespace {

std::unique_ptr<starling::persistence::SqliteAdapter> open_migrated() {
    auto a = starling::persistence::SqliteAdapter::open(":memory:");
    starling::persistence::MigrationRunner(a->connection().raw()).migrate_to_latest();
    return a;
}

// Seed an OCCURRED event = one statements row (modality='occurred', subject_id=actor,
// predicate=action, object_value=theme, observed_at) + one episodic_events row
// (seq, location, participants_json) via EpisodicEventStore::upsert. The 26-column
// statements INSERT mirrors seed_occurred in tests/cpp/test_episodic_event_store.cpp.
void seed_event(starling::persistence::SqliteAdapter& a, const char* tenant,
                const char* stmt_id, const char* actor, const char* action,
                const char* theme, const char* location, const char* participants_json,
                long long seq, const char* observed_at) {
    auto& conn = a.connection();
    const std::string sql =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,"
        "nesting_depth,created_at,updated_at) VALUES('" + std::string(stmt_id) +
        "','" + tenant + "','cog-self','FIRST_PERSON','cognizer','" + actor +
        "','" + action + "','entity','" + theme + "','h-" + stmt_id +
        "','v1','occurred','POS',0.9,'" + observed_at +
        "',0.5,'{}',0.0,'" + observed_at +
        "','user_input','[{\"engram_id\":\"eng-" + stmt_id +
        "\"}]','consolidated','approved',0,'" + observed_at + "','" + observed_at + "')";
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(), sql.c_str(), nullptr, nullptr, &err),
              SQLITE_OK)
        << (err ? err : "");

    starling::store::EpisodicEventStore ep(conn);
    starling::store::EpisodicEventRow row;
    row.statement_id = stmt_id;
    row.tenant_id = tenant;
    row.seq = seq;
    row.location = location;                  // "" → NULL
    row.participants_json = participants_json;
    row.action_raw = action;
    ep.upsert(row);
}

// Task 5.1 variant: seed an OCCURRED event whose evidence_json carries an explicit
// engram_ref (the key does_X_know's Step-2 evidence scan reads) and a caller-set
// canonical_object_hash (so a FactKey can match it). Mirrors seed_event otherwise.
void seed_event_engram(starling::persistence::SqliteAdapter& a, const char* tenant,
                       const char* stmt_id, const char* actor, const char* action,
                       const char* theme, const char* location,
                       const char* participants_json, long long seq,
                       const char* observed_at, const char* engram_ref,
                       const char* canonical_object_hash) {
    auto& conn = a.connection();
    const std::string sql =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,"
        "nesting_depth,created_at,updated_at) VALUES('" + std::string(stmt_id) +
        "','" + tenant + "','cog-self','FIRST_PERSON','cognizer','" + actor +
        "','" + action + "','entity','" + theme + "','" + canonical_object_hash +
        "','v1','occurred','POS',0.9,'" + observed_at +
        "',0.5,'{}',0.0,'" + observed_at +
        "','user_input','[{\"engram_ref\":\"" + engram_ref +
        "\",\"status\":\"active\"}]','consolidated','approved',0,'" + observed_at +
        "','" + observed_at + "')";
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(), sql.c_str(), nullptr, nullptr, &err),
              SQLITE_OK)
        << (err ? err : "");

    starling::store::EpisodicEventStore ep(conn);
    starling::store::EpisodicEventRow row;
    row.statement_id = stmt_id;
    row.tenant_id = tenant;
    row.seq = seq;
    row.location = location;
    row.participants_json = participants_json;
    row.action_raw = action;
    ep.upsert(row);
}

}  // namespace

// Issue 3: double-reconstruct must produce identical results (idempotent upserts,
// no duplicate rows).
TEST(PerceptionReconstructor, IdempotentDoubleReconstruct) {
    auto a = open_migrated();
    const char* T = "t-idem";
    // Same Sally-Anne seeding as the main test.
    seed_event(*a, T, "i0", "Sally", "put",  "ball", "basket", R"(["Sally"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "i1", "Sally", "leave", "room", "",       R"(["Sally"])", 2, "2026-01-01T00:00:02Z");
    seed_event(*a, T, "i2", "Anne",  "move", "ball", "box",    R"(["Anne"])",  3, "2026-01-01T00:00:03Z");

    PerceptionReconstructor recon(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";

    // First reconstruct.
    recon.reconstruct(T);
    PerceptionStateStore ps(a->connection());
    auto sally1 = ps.last_known(T, "Sally", "ball", "location", AS_OF);
    auto anne1  = ps.last_known(T, "Anne",  "ball", "location", AS_OF);
    ASSERT_TRUE(sally1.has_value());
    ASSERT_TRUE(anne1.has_value());
    EXPECT_EQ(sally1->state_value, "basket");
    EXPECT_EQ(anne1->state_value,  "box");
    auto rows_after_1st = ps.perceived_for_theme(T, "Anne", "ball", AS_OF);

    // Second reconstruct — must produce identical last_known, no extra rows.
    recon.reconstruct(T);
    auto sally2 = ps.last_known(T, "Sally", "ball", "location", AS_OF);
    auto anne2  = ps.last_known(T, "Anne",  "ball", "location", AS_OF);
    ASSERT_TRUE(sally2.has_value());
    ASSERT_TRUE(anne2.has_value());
    EXPECT_EQ(sally2->state_value, "basket");
    EXPECT_EQ(anne2->state_value,  "box");
    auto rows_after_2nd = ps.perceived_for_theme(T, "Anne", "ball", AS_OF);

    // No duplicate rows: same count after both runs.
    EXPECT_EQ(rows_after_1st.size(), rows_after_2nd.size())
        << "double reconstruct must not insert duplicate perception_state rows";
}

TEST(PerceptionReconstructor, SallyAnneLocationPresence) {
    auto a = open_migrated();
    const char* T = "t1";
    seed_event(*a, T, "e0", "Sally", "put",  "ball", "basket", R"(["Sally"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "e1", "Sally", "leave", "room", "",       R"(["Sally"])", 2, "2026-01-01T00:00:02Z");
    seed_event(*a, T, "e2", "Anne",  "move", "ball", "box",    R"(["Anne"])",  3, "2026-01-01T00:00:03Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";
    // Sally saw the put (default-present) but LEFT before the move → basket.
    auto sally = ps.last_known(T, "Sally", "ball", "location", AS_OF);
    ASSERT_TRUE(sally.has_value());
    EXPECT_EQ(sally->state_value, "basket");
    // Anne was present throughout → box (and earlier basket, but box is later).
    auto anne = ps.last_known(T, "Anne", "ball", "location", AS_OF);
    ASSERT_TRUE(anne.has_value());
    EXPECT_EQ(anne->state_value, "box");
}

// Task 2.2: told channel.
// Carol tells Dave the ball is in the box. Dave is named ONLY in the tell —
// he must (a) learn the told state (last_known=box) and (b) NOT be credited
// as a physical witness of the put/move events (exactly 1 perception row).
// A purely-absent outsider (Eve) has no perception row at all.
TEST(PerceptionReconstructor, ToldChannelRecipientLearnsStateNotPhysicalWitness) {
    auto a = open_migrated();
    const char* T = "t-tell";
    // Physical events: Sally puts ball in basket, Anne moves it to box.
    seed_event(*a, T, "f0", "Sally", "put",  "ball", "basket", R"(["Sally"])",        1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "f1", "Anne",  "move", "ball", "box",    R"(["Anne"])",         2, "2026-01-01T00:00:02Z");
    // Tell event: Carol (actor) tells Dave (recipient) the ball is in the box.
    // Dave appears ONLY in this tell — never in a physical event.
    seed_event(*a, T, "f2", "Carol", "tell", "ball", "box",    R"(["Carol","Dave"])", 3, "2026-01-01T00:00:03Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";

    // Dave was told ball is in box → last_known = box.
    auto dave = ps.last_known(T, "Dave", "ball", "location", AS_OF);
    ASSERT_TRUE(dave.has_value()) << "Dave should know about the ball via tell";
    EXPECT_EQ(dave->state_value, "box");

    // Dave must NOT be a physical witness of f0/f1 — he has exactly ONE perception row
    // (from the tell, source_event_id = "f2"), not three.
    auto dave_rows = ps.perceived_for_theme(T, "Dave", "ball", AS_OF);
    EXPECT_EQ(dave_rows.size(), 1u)
        << "Dave should have exactly 1 perception row (the tell), not rows for put/move";
    if (!dave_rows.empty()) {
        EXPECT_EQ(dave_rows[0].source_event_id, "f2")
            << "Dave's perception row must come from the tell event";
    }

    // A purely-absent outsider (Eve) has no perception row at all.
    auto eve = ps.last_known(T, "Eve", "ball", "location", AS_OF);
    EXPECT_FALSE(eve.has_value()) << "Eve was never in a physical event or tell — no perception";
}

TEST(PerceptionReconstructor, StrictModeSeparatesReportsFromPhysicalObservations) {
    auto a = open_migrated();
    const char* T = "t-strict-channels";
    seed_event(*a, T, "sf0", "Sally", "put", "ball", "basket",
               R"(["Sally"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "sf1", "Carol", "tell", "ball", "drawer",
               R"(["Carol","Dave"])", 2, "2026-01-01T00:00:02Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct_strict(T, {"Sally", "Anne"});

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";
    auto anne = ps.last_known(T, "Anne", "ball", "observed_location", AS_OF);
    ASSERT_TRUE(anne.has_value());
    EXPECT_EQ(anne->state_value, "basket");
    auto dave = ps.last_known(T, "Dave", "ball", "reported_location", AS_OF);
    ASSERT_TRUE(dave.has_value());
    EXPECT_EQ(dave->state_value, "drawer");
    EXPECT_FALSE(ps.last_known(T, "Dave", "ball", "observed_location", AS_OF).has_value());
    EXPECT_FALSE(ps.last_known(T, "Sally", "ball", "location", AS_OF).has_value());
}

TEST(PerceptionReconstructor, StrictModeDoesNotBackfillFutureParticipants) {
    auto a = open_migrated();
    const char* T = "t-strict-presence";
    seed_event(*a, T, "sp0", "Alice", "put", "ball", "basket",
               R"(["Alice"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "sp1", "Bob", "enter", "room", "",
               R"(["Bob"])", 2, "2026-01-01T00:00:02Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct_strict(T, {"Alice"});

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";
    EXPECT_TRUE(ps.last_known(T, "Alice", "ball", "observed_location", AS_OF).has_value());
    EXPECT_FALSE(ps.last_known(T, "Bob", "ball", "observed_location", AS_OF).has_value());
}

// Phase 4: Unexpected contents (apparent vs actual).
// A closed labelled "Smarties tube" really holds pencils.
//   c0 Anne see   Smarties tube → "Smarties"  (APPARENT content from the label)
//   c1 Anne leave room                          (Anne departs before the reveal)
//   c2 Tom  open  Smarties tube → "pencils"    (ACTUAL content on opening)
// Both see and open write state_dim="content" (NOT "location") to the present
// witnesses. see/open actors ARE physically present (unlike tell), so each is a
// witness of their own event. Anne left before the open → her last content
// perception stays "Smarties"; Tom (present, the opener) learns "pencils".
TEST(PerceptionReconstructor, UnexpectedContentsSeeApparentOpenActual) {
    auto a = open_migrated();
    const char* T = "t-content";
    seed_event(*a, T, "c0", "Anne", "see",   "Smarties tube", "Smarties", R"(["Anne"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "c1", "Anne", "leave", "room",          "",         R"(["Anne"])", 2, "2026-01-01T00:00:02Z");
    seed_event(*a, T, "c2", "Tom",  "open",  "Smarties tube", "pencils",  R"(["Tom"])",  3, "2026-01-01T00:00:03Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";

    // Anne saw the closed tube → apparent content "Smarties" (state_dim="content").
    auto anne = ps.last_known(T, "Anne", "Smarties tube", "content", AS_OF);
    ASSERT_TRUE(anne.has_value()) << "Anne's see must write a content perception";
    EXPECT_EQ(anne->state_value, "Smarties");
    // The see must NOT write a location row (content events are content-dim only).
    auto anne_loc = ps.last_known(T, "Anne", "Smarties tube", "location", AS_OF);
    EXPECT_FALSE(anne_loc.has_value()) << "see/open must write content, not location";

    // Tom opened the tube → actual content "pencils".
    auto tom = ps.last_known(T, "Tom", "Smarties tube", "content", AS_OF);
    ASSERT_TRUE(tom.has_value()) << "Tom's open must write a content perception";
    EXPECT_EQ(tom->state_value, "pencils");

    // Anne left before the open, so her last content perception is still Smarties
    // (she is NOT a default-present witness of Tom's open).
    EXPECT_EQ(anne->state_value, "Smarties")
        << "Anne's last content perception must remain the apparent Smarties";
}

// Phase 4 / code-review fix: close events must NOT write any perception row.
// close is in kActionPredicates but matched no B branch, so a close carrying a
// non-empty location fell through to the physical-location branch and wrote a
// spurious state_dim="location" row on a content-typed container.
//
// Scenario:
//   d0 Anne see   tube → "Smarties" (seq 1) — Anne learns apparent content
//   d1 Anne leave room               (seq 2) — Anne departs
//   d2 Tom  open  tube → "pencils"  (seq 3) — Tom learns actual content (Anne absent)
//   d3 Tom  close tube, location="shelf" (seq 4) — resting-place annotation on the
//                                                   close event; must write NO
//                                                   perception for any witness.
TEST(PerceptionReconstructor, CloseEventWritesNoPerception) {
    auto a = open_migrated();
    const char* T = "t-close";
    seed_event(*a, T, "d0", "Anne", "see",   "tube", "Smarties", R"(["Anne"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "d1", "Anne", "leave", "room", "",         R"(["Anne"])", 2, "2026-01-01T00:00:02Z");
    seed_event(*a, T, "d2", "Tom",  "open",  "tube", "pencils",  R"(["Tom"])",  3, "2026-01-01T00:00:03Z");
    // close carries a non-empty location ("shelf") — the bug caused this to write
    // a spurious state_dim="location" row for all present witnesses (Tom, here).
    seed_event(*a, T, "d3", "Tom",  "close", "tube", "shelf",    R"(["Tom"])",  4, "2026-01-01T00:00:04Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";

    // --- close must NOT write a spurious location row ---
    auto tom_loc = ps.last_known(T, "Tom", "tube", "location", AS_OF);
    EXPECT_FALSE(tom_loc.has_value())
        << "close must NOT write a location perception row (spurious location bug)";
    auto anne_loc = ps.last_known(T, "Anne", "tube", "location", AS_OF);
    EXPECT_FALSE(anne_loc.has_value())
        << "close must NOT write a location perception row for Anne either";

    // --- prior content perceptions remain intact ---
    auto anne_content = ps.last_known(T, "Anne", "tube", "content", AS_OF);
    ASSERT_TRUE(anne_content.has_value()) << "Anne's see must write a content perception";
    EXPECT_EQ(anne_content->state_value, "Smarties");

    auto tom_content = ps.last_known(T, "Tom", "tube", "content", AS_OF);
    ASSERT_TRUE(tom_content.has_value()) << "Tom's open must write a content perception";
    EXPECT_EQ(tom_content->state_value, "pencils");
}

// L1b: content-vs-label disambiguation. A labelled container's label seeds the
// initial content BELIEF (apparent reading); OPENING reveals the TRUTH. A label
// that is re-stated as content AFTER the open ("see/look" emitted again at a later
// seq) must NOT supersede the opened truth — otherwise latest_actual / the deepest
// chain belief pick the re-emitted label, computing the wrong content.
//
// Scene (Smarties/unexpected-contents, handbag labelled "cabbage"):
//   e0 A see   handbag → "cabbage" (seq 1) — apparent label (A+B both present)
//   e1 B leave room                (seq 2) — B departs before the reveal
//   e2 A open  handbag → "hat"     (seq 3) — A reveals the TRUTH (A is the opener)
//   e3 A look  handbag → "cabbage" (seq 4) — the label re-stated as content AFTER
//                                            the open; the bug re-emitted this as a
//                                            content perception, so latest_actual
//                                            picked the label, not the opened truth.
// Assert: the HIGHEST-position content value for the theme is "hat" (truth), NOT a
// re-emitted "cabbage"; A (opened) last-perceived content == "hat"; B (left before
// the open) last-perceived content == "cabbage" (label-belief / false belief).
TEST(PerceptionReconstructor, LabelNotReEmittedAsContentAfterOpen) {
    auto a = open_migrated();
    const char* T = "t-label-after-open";
    seed_event(*a, T, "e0", "A", "see",   "handbag", "cabbage", R"(["A","B"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "e1", "B", "leave", "room",    "",        R"(["B"])",     2, "2026-01-01T00:00:02Z");
    seed_event(*a, T, "e2", "A", "open",  "handbag", "hat",     R"(["A"])",     3, "2026-01-01T00:00:03Z");
    // The label re-read as a content event AFTER the open — the cabbage->hat->cabbage
    // thrash. This is just the label being re-stated as content, not a new reveal.
    seed_event(*a, T, "e3", "A", "look",  "handbag", "cabbage", R"(["A"])",     4, "2026-01-01T00:00:04Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";

    // Ground truth = highest-position content value across ALL cognizers. The opened
    // "hat" must win; a label re-emitted at a LATER seq must NOT supersede the truth.
    EXPECT_EQ(ps.latest_actual(T, "handbag", "content", AS_OF), "hat")
        << "the opened truth (hat) must be the highest-position content, not the re-emitted label";

    // A opened the container → last content perception is the truth "hat".
    auto a_content = ps.last_known(T, "A", "handbag", "content", AS_OF);
    ASSERT_TRUE(a_content.has_value()) << "A's open must write a content perception";
    EXPECT_EQ(a_content->state_value, "hat")
        << "the opener's last content perception is the truth, not a later re-emitted label";

    // B never opened → keeps the label-belief "cabbage" (false belief about content).
    auto b_content = ps.last_known(T, "B", "handbag", "content", AS_OF);
    ASSERT_TRUE(b_content.has_value()) << "B saw the label → has a content perception";
    EXPECT_EQ(b_content->state_value, "cabbage")
        << "B never opened the container → still believes content == label (cabbage)";
}

// Task 5.1: does_X_know event-awareness. The adapter-aware reconstructor ctor feeds
// each physical witness's perceived-event engram into the KnowledgeFrontier
// presence_log, so does_X_know() can tell a witness apart from a non-witness.
//
// Scene: Sally puts the ball in the basket (Sally+Anne present), Anne moves it to
// the box. Both Sally and Anne physically witness both events, so each has the
// shared event engram visible. Charlie is never present.
//
// does_X_know returns NotKnown when the queried fact's evidence engram is visible
// to X via the presence_log (an information-access path exists) but X hasn't
// directly asserted it; Unknowable when no visible evidence path exists. So a
// witness → NotKnown, a non-witness → Unknowable. The connection-only ctor writes
// NO presence_log rows, so even a witness is Unknowable there (proves the adapter
// overload is what enables the awareness).
TEST(PerceptionReconstructor, DoesXKnowReflectsEventWitnessing) {
    auto a = open_migrated();
    const char* T = "t-know";
    // Shared engram across both events (mirrors the real remember() path, where one
    // narrative engram anchors all its OCCURRED events). The move's canonical hash
    // is the FactKey we query "ball located_at box" against.
    const char* ENG = "eng-scene-1";
    const char* HASH_BOX = "hash-ball-box";
    seed_event_engram(*a, T, "g0", "Sally", "put",  "ball", "basket",
                      R"(["Sally","Anne"])", 1, "2026-01-01T00:00:01Z", ENG, "hash-ball-basket");
    seed_event_engram(*a, T, "g1", "Anne",  "move", "ball", "box",
                      R"(["Sally","Anne"])", 2, "2026-01-01T00:00:02Z", ENG, HASH_BOX);

    // Reconstruct WITH the adapter → also records presence into the frontier.
    PerceptionReconstructor recon(a->connection(), *a);
    recon.reconstruct(T);

    starling::cognizer::KnowledgeFrontier frontier(*a);
    const char* AS_OF = "2026-01-02T00:00:00Z";
    starling::tom::mentalizing::FactKey fact;
    fact.subject_kind = "cognizer";  // matches the seeded subject_kind
    fact.subject_id = "Anne";        // the move event's subject
    fact.predicate = "move";
    fact.canonical_object_hash = HASH_BOX;

    using starling::tom::mentalizing::KnowsResult;
    using starling::tom::mentalizing::does_X_know;

    // Anne witnessed the move event → its engram is visible → NotKnown (access path).
    EXPECT_EQ(does_X_know(*a, frontier, "Anne", fact, T, AS_OF), KnowsResult::NotKnown)
        << "a witness must have a visible evidence path to the event fact";
    // Sally was present throughout → also has the engram visible.
    EXPECT_EQ(does_X_know(*a, frontier, "Sally", fact, T, AS_OF), KnowsResult::NotKnown)
        << "Sally witnessed both events → visible evidence path";
    // Charlie never appeared → no presence_log entry → Unknowable.
    EXPECT_EQ(does_X_know(*a, frontier, "Charlie", fact, T, AS_OF), KnowsResult::Unknowable)
        << "a non-witness has no visible evidence path";
}

// Counterpart: the connection-only ctor must NOT touch the frontier (phase-1..4
// behavior preserved). Same scene, but reconstructed WITHOUT the adapter → no
// presence_log rows → even a witness is Unknowable.
TEST(PerceptionReconstructor, ConnectionOnlyCtorDoesNotRecordFrontier) {
    auto a = open_migrated();
    const char* T = "t-noknow";
    const char* ENG = "eng-scene-2";
    const char* HASH_BOX = "hash2-ball-box";
    seed_event_engram(*a, T, "h0", "Sally", "put",  "ball", "basket",
                      R"(["Sally","Anne"])", 1, "2026-01-01T00:00:01Z", ENG, "hash2-ball-basket");
    seed_event_engram(*a, T, "h1", "Anne",  "move", "ball", "box",
                      R"(["Sally","Anne"])", 2, "2026-01-01T00:00:02Z", ENG, HASH_BOX);

    PerceptionReconstructor recon(a->connection());  // connection-only
    recon.reconstruct(T);

    starling::cognizer::KnowledgeFrontier frontier(*a);
    const char* AS_OF = "2026-01-02T00:00:00Z";
    starling::tom::mentalizing::FactKey fact;
    fact.subject_kind = "cognizer";
    fact.subject_id = "Anne";
    fact.predicate = "move";
    fact.canonical_object_hash = HASH_BOX;

    using starling::tom::mentalizing::KnowsResult;
    using starling::tom::mentalizing::does_X_know;
    // No presence recorded → Anne's evidence path is invisible → Unknowable.
    EXPECT_EQ(does_X_know(*a, frontier, "Anne", fact, T, AS_OF), KnowsResult::Unknowable)
        << "connection-only ctor must not populate the presence_log";
}

// TEST A: multi-room — agent who LEFT a room does not witness events that happen there later.
// Timeline:
//   r0 Alice enter kitchen   (Alice+Bob both arrive)
//   r1 Bob   enter kitchen
//   r2 Alice find  apple, location="box"  (both in kitchen; both witness apple→box)
//   r3 Alice leave kitchen
//   r4 Alice enter garden
//   r5 Bob   move  apple, location="basket"  (Bob in kitchen; Alice in garden → Alice must NOT witness)
// Assert: Bob's last known apple = "basket"; Alice's last known apple = "box" (no "basket" row).
TEST(PerceptionReconstructor, MultiRoomLeftAgentDoesNotWitnessLaterMove) {
    auto a = open_migrated();
    const char* T = "t-multiroom-a";
    // Alice and Bob enter kitchen (enter events: theme = room name in object_value).
    seed_event(*a, T, "r0", "Alice", "enter", "kitchen", "", R"(["Alice"])", 1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "r1", "Bob",   "enter", "kitchen", "", R"(["Bob"])",   2, "2026-01-01T00:00:02Z");
    // Both in kitchen; Alice finds apple in box.
    seed_event(*a, T, "r2", "Alice", "find", "apple", "box", R"(["Alice","Bob"])", 3, "2026-01-01T00:00:03Z");
    // Alice leaves kitchen then enters garden.
    seed_event(*a, T, "r3", "Alice", "leave", "kitchen", "", R"(["Alice"])", 4, "2026-01-01T00:00:04Z");
    seed_event(*a, T, "r4", "Alice", "enter", "garden",  "", R"(["Alice"])", 5, "2026-01-01T00:00:05Z");
    // Bob (still in kitchen) moves apple to basket — Alice is in garden, must NOT witness.
    seed_event(*a, T, "r5", "Bob", "move", "apple", "basket", R"(["Bob"])", 6, "2026-01-01T00:00:06Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";

    // Bob was in the kitchen for the move → should see "basket".
    auto bob_apple = ps.last_known(T, "Bob", "apple", "location", AS_OF);
    ASSERT_TRUE(bob_apple.has_value()) << "Bob witnessed the move and must have a perception row";
    EXPECT_EQ(bob_apple->state_value, "basket");

    // Alice left the kitchen before the move → her last knowledge is still "box".
    auto alice_apple = ps.last_known(T, "Alice", "apple", "location", AS_OF);
    ASSERT_TRUE(alice_apple.has_value()) << "Alice witnessed the find (box) and must have a perception row";
    EXPECT_EQ(alice_apple->state_value, "box")
        << "Alice left kitchen before the move — she must NOT have learned basket";

    // Strict: Alice must have NO perception row sourced from event r5 (the basket move).
    auto alice_rows = ps.perceived_for_theme(T, "Alice", "apple", AS_OF);
    for (const auto& row : alice_rows) {
        EXPECT_NE(row.source_event_id, "r5")
            << "Alice must not have a perception row from the kitchen move (she was in garden)";
    }
}

// TEST B: session re-enter — only the agent who re-entered witnesses the next move.
// Timeline:
//   s0 Avery  enter basement
//   s1 Nathan enter basement
//   s2 Abigail enter basement
//   s3 Avery  move corn location="green_bathtub"   (all three witness)
//   s4 Avery   leave basement
//   s5 Nathan  leave basement
//   s6 Abigail leave basement
//   s7 Avery   enter waiting_room
//   s8 Nathan  enter waiting_room
//   s9 Abigail enter waiting_room
//   s10 Abigail enter basement   (only Abigail goes back; Nathan+Avery stay in waiting_room)
//   s11 Abigail move corn location="green_bucket"  (only Abigail witnesses)
// Assert: Abigail last known corn = "green_bucket"; Nathan = "green_bathtub"; Avery = "green_bathtub".
TEST(PerceptionReconstructor, SessionReEnterOnlyReturnerWitnessesMove) {
    auto a = open_migrated();
    const char* T = "t-reenter-b";
    // All three enter basement.
    seed_event(*a, T, "s0", "Avery",   "enter", "basement", "", R"(["Avery"])",   1, "2026-01-01T00:00:01Z");
    seed_event(*a, T, "s1", "Nathan",  "enter", "basement", "", R"(["Nathan"])",  2, "2026-01-01T00:00:02Z");
    seed_event(*a, T, "s2", "Abigail", "enter", "basement", "", R"(["Abigail"])", 3, "2026-01-01T00:00:03Z");
    // All three witness: corn → green_bathtub.
    seed_event(*a, T, "s3", "Avery", "move", "corn", "green_bathtub",
               R"(["Avery","Nathan","Abigail"])", 4, "2026-01-01T00:00:04Z");
    // All leave basement.
    seed_event(*a, T, "s4", "Avery",   "leave", "basement", "", R"(["Avery"])",   5, "2026-01-01T00:00:05Z");
    seed_event(*a, T, "s5", "Nathan",  "leave", "basement", "", R"(["Nathan"])",  6, "2026-01-01T00:00:06Z");
    seed_event(*a, T, "s6", "Abigail", "leave", "basement", "", R"(["Abigail"])", 7, "2026-01-01T00:00:07Z");
    // All enter waiting_room.
    seed_event(*a, T, "s7", "Avery",   "enter", "waiting_room", "", R"(["Avery"])",   8, "2026-01-01T00:00:08Z");
    seed_event(*a, T, "s8", "Nathan",  "enter", "waiting_room", "", R"(["Nathan"])",  9, "2026-01-01T00:00:09Z");
    seed_event(*a, T, "s9", "Abigail", "enter", "waiting_room", "", R"(["Abigail"])", 10, "2026-01-01T00:00:10Z");
    // Only Abigail goes back to basement.
    seed_event(*a, T, "s10", "Abigail", "enter", "basement", "", R"(["Abigail"])", 11, "2026-01-01T00:00:11Z");
    // Abigail moves corn to green_bucket — Nathan and Avery are in waiting_room; must NOT witness.
    seed_event(*a, T, "s11", "Abigail", "move", "corn", "green_bucket",
               R"(["Abigail"])", 12, "2026-01-01T00:00:12Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-01-02T00:00:00Z";

    // Abigail re-entered basement and moved the corn → she knows "green_bucket".
    auto abigail_corn = ps.last_known(T, "Abigail", "corn", "location", AS_OF);
    ASSERT_TRUE(abigail_corn.has_value()) << "Abigail must have a corn perception row";
    EXPECT_EQ(abigail_corn->state_value, "green_bucket");

    // Nathan stayed in waiting_room → his last known corn is still "green_bathtub".
    auto nathan_corn = ps.last_known(T, "Nathan", "corn", "location", AS_OF);
    ASSERT_TRUE(nathan_corn.has_value()) << "Nathan witnessed the first move (green_bathtub)";
    EXPECT_EQ(nathan_corn->state_value, "green_bathtub")
        << "Nathan is in waiting_room, not basement — must NOT have learned green_bucket";

    // Avery stayed in waiting_room → also still "green_bathtub".
    auto avery_corn = ps.last_known(T, "Avery", "corn", "location", AS_OF);
    ASSERT_TRUE(avery_corn.has_value()) << "Avery witnessed the first move (green_bathtub)";
    EXPECT_EQ(avery_corn->state_value, "green_bathtub")
        << "Avery is in waiting_room, not basement — must NOT have learned green_bucket";

    // Strict: neither Nathan nor Avery has a perception row from s11 (the green_bucket move).
    auto nathan_rows = ps.perceived_for_theme(T, "Nathan", "corn", AS_OF);
    for (const auto& row : nathan_rows) {
        EXPECT_NE(row.source_event_id, "s11")
            << "Nathan must not have a perception row from the basement move (he was in waiting_room)";
    }
    auto avery_rows = ps.perceived_for_theme(T, "Avery", "corn", AS_OF);
    for (const auto& row : avery_rows) {
        EXPECT_NE(row.source_event_id, "s11")
            << "Avery must not have a perception row from the basement move (she was in waiting_room)";
    }
}

TEST(PerceptionReconstructor, SubsecondEventsInSameSecondPreserveChronologicalOrder) {
    auto a = open_migrated();
    const char* T = "t-subsec";
    // Lexical order would rank ".5Z" BEFORE "Z"; chronological order puts whole-second first, ".5Z" second.
    seed_event(*a, T, "sub-0", "Sally", "put",  "ball", "basket", R"(["Sally"])", 1, "2026-06-01T00:00:00Z");
    seed_event(*a, T, "sub-1", "Sally", "move", "ball", "box",    R"(["Sally"])", 2, "2026-06-01T00:00:00.5Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-06-02T00:00:00Z";
    EXPECT_EQ(ps.latest_actual(T, "ball", "location", AS_OF), "box");
    const auto sally = ps.last_known(T, "Sally", "ball", "location", AS_OF);
    ASSERT_TRUE(sally.has_value());
    EXPECT_EQ(sally->state_value, "box");
}

TEST(PerceptionReconstructor, EqualInstantEventsRespectSeqOrderAndTieBreakQueries) {
    auto a = open_migrated();
    const char* T = "t-eq-seq";
    // Insert seq=20 BEFORE seq=10 with identical observed_at: reconstructor and store must pick seq=20 as latest.
    seed_event(*a, T, "ev-20", "Sally", "move", "ball", "box",    R"(["Sally"])", 20, "2026-06-01T00:00:00Z");
    seed_event(*a, T, "ev-10", "Sally", "put",  "ball", "basket", R"(["Sally"])", 10, "2026-06-01T00:00:00Z");

    PerceptionReconstructor recon(a->connection());
    recon.reconstruct(T);

    PerceptionStateStore ps(a->connection());
    const char* AS_OF = "2026-06-02T00:00:00Z";
    EXPECT_EQ(ps.latest_actual(T, "ball", "location", AS_OF), "box");
    const auto sally = ps.last_known(T, "Sally", "ball", "location", AS_OF);
    ASSERT_TRUE(sally.has_value());
    EXPECT_EQ(sally->state_value, "box");
    const auto timeline = ps.perceived_for_theme(T, "Sally", "ball", AS_OF);
    ASSERT_EQ(timeline.size(), 2u);
    EXPECT_EQ(timeline[0].source_event_id, "ev-10");
    EXPECT_EQ(timeline[1].source_event_id, "ev-20");
}

TEST(PerceptionReconstructor, StrictMultiRoomEnterAndCloseScopePresenceWitnessesToSameRoom) {
    auto a = open_migrated();
    const char* T = "t-strict-room-witness";
    seed_event_engram(*a, T, "mr0", "Bo",  "enter", "kitchen", "", R"(["Bo"])",  1,
                      "2026-06-01T00:00:01Z", "eng-mr0", "hmr0");
    seed_event_engram(*a, T, "mr1", "Ann", "enter", "room",    "", R"(["Ann"])", 2,
                      "2026-06-01T00:00:02Z", "eng-mr1", "hmr1");
    seed_event_engram(*a, T, "mr2", "Ann", "close", "box", "shelf", R"(["Ann"])", 3,
                      "2026-06-01T00:00:03Z", "eng-mr2", "hmr2");

    PerceptionReconstructor recon(a->connection(), *a);
    recon.reconstruct_strict(T, {});

    starling::cognizer::KnowledgeFrontier frontier(*a);
    const auto bo_vis = frontier.visible_engrams_at(T, "Bo", "2026-06-02T00:00:00Z");
    EXPECT_TRUE(bo_vis.contains("eng-mr0"));
    EXPECT_FALSE(bo_vis.contains("eng-mr1"))
        << "Bo in kitchen must NOT receive a witness row when Ann enters room";
    EXPECT_FALSE(bo_vis.contains("eng-mr2"))
        << "Bo in kitchen must NOT receive a witness row when Ann closes box in room";

    const auto ann_vis = frontier.visible_engrams_at(T, "Ann", "2026-06-02T00:00:00Z");
    EXPECT_FALSE(ann_vis.contains("eng-mr0"));
    EXPECT_TRUE(ann_vis.contains("eng-mr1"));
    EXPECT_TRUE(ann_vis.contains("eng-mr2"));
}

TEST(PerceptionReconstructor, IgnoresRejectedOrForgottenRoomTransfersAndPrunesStaleWitnessesOnRerun) {
    // 1. Round 9 Finding #8: Rejected AND forgotten room transfers are ignored by fresh reconstruct_strict!
    {
        auto a = open_migrated();
        const char* T = "t-ign-rej-fgt";
        // Bo enters room; rejected transfer sends Bo to kitchen; forgotten leave removes Bo;
        // Ann enters room -> Bo is STILL in room and MUST witness Ann's entry!
        seed_event_engram(*a, T, "rf0", "Bo",  "enter", "room",    "", R"(["Bo"])",  1,
                          "2026-06-01T00:00:01Z", "eng-rf0", "hrf0");
        seed_event_engram(*a, T, "rf1", "Bo",  "enter", "kitchen", "", R"(["Bo"])",  2,
                          "2026-06-01T00:00:02Z", "eng-rf1", "hrf1");
        seed_event_engram(*a, T, "rf2", "Bo",  "leave", "room",    "", R"(["Bo"])",  3,
                          "2026-06-01T00:00:03Z", "eng-rf2", "hrf2");
        seed_event_engram(*a, T, "rf3", "Ann", "enter", "room",    "", R"(["Ann"])", 4,
                          "2026-06-01T00:00:04Z", "eng-rf3", "hrf3");
        a->connection().exec(
            "UPDATE statements SET review_status='rejected' WHERE id='rf1';"
            "UPDATE statements SET consolidation_state='forgotten' WHERE id='rf2';");

        PerceptionReconstructor recon(a->connection(), *a);
        recon.reconstruct_strict(T, {});

        starling::cognizer::KnowledgeFrontier frontier(*a);
        const auto bo_vis = frontier.visible_engrams_at(T, "Bo", "2026-06-02T00:00:00Z");
        EXPECT_TRUE(bo_vis.contains("eng-rf0"));
        EXPECT_FALSE(bo_vis.contains("eng-rf1"));
        EXPECT_FALSE(bo_vis.contains("eng-rf2"));
        EXPECT_TRUE(bo_vis.contains("eng-rf3"))
            << "Rejected/forgotten room transfers must not expel Bo from room";
    }

    // 2. Round 9 Finding #9 Part A: Explicit reconstruct_strict rerun deletes stale erroneous
    //    witnesses on episodic-only engrams while never touching source-turn engrams!
    {
        auto a = open_migrated();
        const char* T = "t-rerun-prune";
        seed_event_engram(*a, T, "rp0", "Bo",  "enter", "kitchen", "", R"(["Bo"])",  1,
                          "2026-06-01T00:00:01Z", "eng-rp0", "hrp0");
        seed_event_engram(*a, T, "rp1", "Ann", "enter", "room",    "", R"(["Ann"])", 2,
                          "2026-06-01T00:00:02Z", "eng-rp1", "hrp1");
        // Seed a source-turn engram with an extra presence row to prove source-turn engrams are untouched.
        a->connection().exec(
            "INSERT INTO engrams(id,tenant_id,content_hash,source_kind,ingest_policy,ingest_mode,"
            "privacy_class,retention_mode,refcount,payload_inline,created_at,adapter_name,source_item_id) VALUES"
            "('eng-src-turn','t-rerun-prune','hash-src-turn','user_input','auto','whole_record',"
            "'internal','audit_retain',1,X'7B7D','2026-06-01T00:00:00Z','source_turns','item-src-turn');"
            "INSERT INTO source_documents(tenant_id,holder_id,engram_ref,registered_at) VALUES"
            "('t-rerun-prune','Ann','eng-src-turn','2026-06-01T00:00:00Z');"
            "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
            "('p-rp-stale','t-rerun-prune','Bo','eng-rp1','2026-06-01T00:00:02Z','default','authoritative'),"
            "('p-src-keep','t-rerun-prune','Carol','eng-src-turn','2026-06-01T00:00:00Z','default','authoritative');");

        PerceptionReconstructor recon(a->connection(), *a);
        recon.reconstruct_strict(T, {});

        starling::cognizer::KnowledgeFrontier frontier(*a);
        const auto bo_vis = frontier.visible_engrams_at(T, "Bo", "2026-06-02T00:00:00Z");
        EXPECT_TRUE(bo_vis.contains("eng-rp0"));
        EXPECT_FALSE(bo_vis.contains("eng-rp1"))
            << "reconstruct_strict rerun must prune stale Bo witness row on episodic-only eng-rp1";
        EXPECT_TRUE(frontier.visible_engrams_at(T, "Carol", "2026-06-02T00:00:00Z")
                        .contains("eng-src-turn"));
    }
}

TEST(PerceptionReconstructor, RejectedOrForgottenTransfersPruneStaleRowsAndPreserveCorroboratedGrants) {
    auto count_sql = [](sqlite3* db, const char* sql) -> int {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK) return -1;
        int n = (sqlite3_step(s) == SQLITE_ROW) ? sqlite3_column_int(s, 0) : -1;
        sqlite3_finalize(s);
        return n;
    };

    // 1. Round 10 P2 #10: Approved transfer/event changed to rejected/forgotten + strict rerun
    //    prunes stale witnesses AND stale perception_state cleanly (exact parity with fresh DB: 6 witnesses!).
    {
        auto seed_scene = [](starling::persistence::SqliteAdapter& a, const char* T) {
            seed_event_engram(a, T, "tr0", "Bo",  "enter", "room",    "",        R"(["Bo"])",  1,
                              "2026-06-01T00:00:01Z", "eng-tr0", "htr0");
            seed_event_engram(a, T, "tr1", "Ann", "enter", "room",    "",        R"(["Ann"])", 2,
                              "2026-06-01T00:00:02Z", "eng-tr1", "htr1");
            seed_event_engram(a, T, "tr2", "Bo",  "enter", "kitchen", "",        R"(["Bo"])",  3,
                              "2026-06-01T00:00:03Z", "eng-tr2", "htr2");
            seed_event_engram(a, T, "tr3", "Bo",  "place", "cup",     "counter", R"(["Bo"])",  4,
                              "2026-06-01T00:00:04Z", "eng-tr3", "htr3");
            seed_event_engram(a, T, "tr4", "Ann", "place", "box",     "shelf",   R"(["Ann"])", 5,
                              "2026-06-01T00:00:05Z", "eng-tr4", "htr4");
            seed_event_engram(a, T, "tr5", "Cy",  "enter", "garden",  "",        R"(["Cy"])",  6,
                              "2026-06-01T00:00:06Z", "eng-tr5", "htr5");
        };

        auto a_rerun = open_migrated();
        const char* T = "t-reject-rerun";
        seed_scene(*a_rerun, T);

        // Initial strict run with all 6 events approved.
        PerceptionReconstructor(a_rerun->connection(), *a_rerun).reconstruct_strict(T, {});
        EXPECT_EQ(count_sql(a_rerun->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log"), 7);
        EXPECT_EQ(count_sql(a_rerun->connection().raw(),
                            "SELECT COUNT(*) FROM perception_state WHERE source_event_id='tr3'"), 1);

        // Now mark tr2 rejected and tr3 forgotten, then rerun reconstruct_strict.
        a_rerun->connection().exec(
            "UPDATE statements SET review_status='rejected' WHERE id='tr2';"
            "UPDATE statements SET consolidation_state='forgotten' WHERE id='tr3';");
        PerceptionReconstructor(a_rerun->connection(), *a_rerun).reconstruct_strict(T, {});

        // Fresh baseline DB with tr2 already rejected and tr3 already forgotten.
        auto a_fresh = open_migrated();
        seed_scene(*a_fresh, T);
        a_fresh->connection().exec(
            "UPDATE statements SET review_status='rejected' WHERE id='tr2';"
            "UPDATE statements SET consolidation_state='forgotten' WHERE id='tr3';");
        PerceptionReconstructor(a_fresh->connection(), *a_fresh).reconstruct_strict(T, {});

        EXPECT_EQ(count_sql(a_fresh->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log"), 6);
        EXPECT_EQ(count_sql(a_rerun->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log"), 6);
        EXPECT_EQ(count_sql(a_rerun->connection().raw(),
                            "SELECT COUNT(*) FROM perception_state WHERE source_event_id='tr3'"), 0);
        EXPECT_EQ(count_sql(a_rerun->connection().raw(),
                            "SELECT COUNT(*) FROM perception_state"),
                  count_sql(a_fresh->connection().raw(),
                            "SELECT COUNT(*) FROM perception_state"));

        starling::cognizer::KnowledgeFrontier frontier(*a_rerun);
        const auto bo_vis = frontier.visible_engrams_at(T, "Bo", "2026-06-02T00:00:00Z");
        EXPECT_FALSE(bo_vis.contains("eng-tr2"));
        EXPECT_FALSE(bo_vis.contains("eng-tr3"));
        EXPECT_TRUE(bo_vis.contains("eng-tr4"));

        PerceptionStateStore ps(a_rerun->connection());
        const auto bo_cup = ps.last_known(T, "Bo", "cup", "observed_location", "2026-06-02T00:00:00Z");
        EXPECT_FALSE(bo_cup.has_value());
        const auto bo_box = ps.last_known(T, "Bo", "box", "observed_location", "2026-06-02T00:00:00Z");
        ASSERT_TRUE(bo_box.has_value());
        EXPECT_EQ(bo_box->state_value, "shelf");
    }

    // 2. Round 10 P2 #11: Non-episodic authoritative statement naming Cy on an episodic engram
    //    protects Cy's cognizer_presence_log row during reconstruct_strict pruning!
    {
        auto a = open_migrated();
        const char* T = "t-corrob-keep";
        seed_event_engram(*a, T, "ck0", "Ann", "enter", "room", "",      R"(["Ann"])", 1,
                          "2026-06-01T00:00:01Z", "eng-ck0", "hck0");
        seed_event_engram(*a, T, "ck1", "Ann", "place", "box",  "shelf", R"(["Ann"])", 2,
                          "2026-06-01T00:00:02Z", "eng-ck1", "hck1");
        a->connection().exec(
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
            "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
            "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
            "('st-cy-auth','t-corrob-keep','Cy','first_person','cognizer','Ann','noted','str','box on shelf',"
            "'hcy-auth','v1','knows','POS',0.9,'2026-06-01T00:00:02Z',0.5,'{}',0.0,'2026-06-01T00:00:02Z',"
            "'user_input','[{\"engram_ref\":\"eng-ck1\"}]','[\"Cy\"]',1,'consolidated','approved',0,"
            "'2026-06-01T00:00:02Z','2026-06-01T00:00:02Z');"
            "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
            "('p-cy-corrob','t-corrob-keep','Cy','eng-ck1','2026-06-01T00:00:02Z','default','authoritative'),"
            "('p-bo-stale','t-corrob-keep','Bo','eng-ck1','2026-06-01T00:00:02Z','default','authoritative');");

        PerceptionReconstructor(a->connection(), *a).reconstruct_strict(T, {});

        starling::cognizer::KnowledgeFrontier frontier(*a);
        EXPECT_TRUE(frontier.visible_engrams_at(T, "Cy", "2026-06-02T00:00:00Z").contains("eng-ck1"))
            << "Separately corroborated non-episodic grant for Cy must survive strict pruning";
        EXPECT_FALSE(frontier.visible_engrams_at(T, "Bo", "2026-06-02T00:00:00Z").contains("eng-ck1"))
            << "Uncorroborated stale witness Bo must still be pruned";
        EXPECT_EQ(count_sql(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log WHERE cognizer_id='Cy' AND engram_id='eng-ck1'"),
                  1);
        EXPECT_EQ(count_sql(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log WHERE cognizer_id='Bo' AND engram_id='eng-ck1'"),
                  0);
    }

    // 3. Round 11 P2 #10: When an approved transfer is later rejected and only a LATER
    //    independent non-episodic statement (D7) corroborates Bo on an earlier placement (D5),
    //    reconstruct_strict retimes Bo's presence row from D5 to D7 so D5/D6 visibility is false.
    {
        auto a = open_migrated();
        const char* T = "t-corrob-retime";
        seed_event_engram(*a, T, "rt1", "Bo",  "enter", "kitchen", "",      R"(["Bo"])",  1,
                          "2026-06-01T00:00:00Z", "eng-rt1", "hrt1");
        seed_event_engram(*a, T, "rt2", "Ann", "enter", "room",    "",      R"(["Ann"])", 2,
                          "2026-06-02T00:00:00Z", "eng-rt2", "hrt2");
        seed_event_engram(*a, T, "rt3", "Bo",  "enter", "room",    "",      R"(["Bo"])",  3,
                          "2026-06-03T00:00:00Z", "eng-rt3", "hrt3");
        seed_event_engram(*a, T, "rt4", "Ann", "place", "box",     "shelf", R"(["Ann"])", 4,
                          "2026-06-05T00:00:00Z", "eng-rt4", "hrt4");
        PerceptionReconstructor(a->connection(), *a).reconstruct_strict(T, {});

        a->connection().exec(
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
            "affect_json,activation,last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
            "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
            "('st-bo-d7','t-corrob-retime','Bo','first_person','cognizer','Ann','noted','str','box on shelf',"
            "'hbo-d7','v1','knows','POS',0.9,'2026-06-07T00:00:00Z',0.5,'{}',0.0,'2026-06-07T00:00:00Z',"
            "'user_input','[{\"engram_ref\":\"eng-rt4\"}]','[\"Bo\"]',1,'consolidated','approved',0,"
            "'2026-06-07T00:00:00Z','2026-06-07T00:00:00Z');");
        starling::cognizer::KnowledgeFrontier frontier(*a);
        frontier.record_presence_from_statement(T, {"Bo"}, "eng-rt4", "2026-06-07T00:00:00Z", a->connection());

        a->connection().exec("UPDATE statements SET review_status='rejected' WHERE id='rt3';");
        PerceptionReconstructor(a->connection(), *a).reconstruct_strict(T, {});

        EXPECT_FALSE(frontier.visible_engrams_at(T, "Bo", "2026-06-05T12:00:00Z").contains("eng-rt4"));
        EXPECT_FALSE(frontier.visible_engrams_at(T, "Bo", "2026-06-06T12:00:00Z").contains("eng-rt4"));
        EXPECT_TRUE(frontier.visible_engrams_at(T, "Bo", "2026-06-07T12:00:00Z").contains("eng-rt4"));

        // 4. Round 12 P2 #8: Adding a second D9 presence row must NOT prevent retiming
        //    stale D5 to D7 when the transfer is rejected (retains both D7 and D9).
        a->connection().exec(
            "UPDATE cognizer_presence_log SET observed_at='2026-06-05T00:00:00Z' "
            "WHERE tenant_id='t-corrob-retime' AND cognizer_id='Bo' AND engram_id='eng-rt4';"
            "INSERT INTO cognizer_presence_log("
            "id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES("
            "'p-bo-d9','t-corrob-retime','Bo','eng-rt4','2026-06-09T00:00:00Z','default','authoritative');");
        PerceptionReconstructor(a->connection(), *a).reconstruct_strict(T, {});
        EXPECT_EQ(count_sql(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log "
                            "WHERE cognizer_id='Bo' AND engram_id='eng-rt4'"),
                  2);
        EXPECT_EQ(count_sql(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log "
                            "WHERE cognizer_id='Bo' AND engram_id='eng-rt4' "
                            "  AND observed_at='2026-06-07T00:00:00Z'"),
                  1);
        EXPECT_EQ(count_sql(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log "
                            "WHERE cognizer_id='Bo' AND engram_id='eng-rt4' "
                            "  AND observed_at='2026-06-09T00:00:00Z'"),
                  1);
        EXPECT_FALSE(frontier.visible_engrams_at(T, "Bo", "2026-06-05T12:00:00Z").contains("eng-rt4"));
        EXPECT_FALSE(frontier.visible_engrams_at(T, "Bo", "2026-06-06T12:00:00Z").contains("eng-rt4"));
        EXPECT_TRUE(frontier.visible_engrams_at(T, "Bo", "2026-06-07T12:00:00Z").contains("eng-rt4"));

        // 5. Round 12 P2 #9: Reapproving the rejected transfer and reconstructing again
        //    pulls Bo's earliest witness time back from D7 to D5 while preserving the D9 row.
        a->connection().exec("UPDATE statements SET review_status='approved' WHERE id='rt3';");
        PerceptionReconstructor(a->connection(), *a).reconstruct_strict(T, {});
        EXPECT_EQ(count_sql(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log "
                            "WHERE cognizer_id='Bo' AND engram_id='eng-rt4' "
                            "  AND observed_at='2026-06-05T00:00:00Z'"),
                  1);
        EXPECT_EQ(count_sql(a->connection().raw(),
                            "SELECT COUNT(*) FROM cognizer_presence_log "
                            "WHERE cognizer_id='Bo' AND engram_id='eng-rt4' "
                            "  AND observed_at='2026-06-09T00:00:00Z'"),
                  1);
        EXPECT_TRUE(frontier.visible_engrams_at(T, "Bo", "2026-06-05T12:00:00Z").contains("eng-rt4"));
        EXPECT_TRUE(frontier.visible_engrams_at(T, "Bo", "2026-06-06T12:00:00Z").contains("eng-rt4"));
        EXPECT_TRUE(frontier.visible_engrams_at(T, "Bo", "2026-06-07T12:00:00Z").contains("eng-rt4"));
    }
}
