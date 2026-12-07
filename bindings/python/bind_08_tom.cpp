// bind_08_tom — 09_tom: mentalizing / common ground entry / ToMEngine / belief tracker
// Split verbatim from bindings/python/module.cpp (original lines 1010-1170).
// Registration order across bind_01..bind_12 mirrors the original file and is
// load-bearing (pybind11 requires base classes registered before derived).

#include "bind_common.hpp"

#include <vector>
#include "starling/tom/mentalizing.hpp"
#include "starling/tom/common_ground.hpp"
#include "starling/tom/depth_estimator.hpp"
#include "starling/tom/second_order.hpp"
#include "starling/tom/tom_engine.hpp"
#include "starling/tom/belief_tracker.hpp"
#include "starling/tom/nesting_depth_writer.hpp"
#include "starling/cognizer/cognizer_hub.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

namespace starling::bindings {

void bind_08_tom(pybind11::module_& m) {
    using namespace pybind11::literals;

    // ── 09_tom ─────────────────────────────────────────────────────────────

    // FactKey — read-write (builders need to set fields)
    py::class_<starling::tom::mentalizing::FactKey>(m, "FactKey")
        .def(py::init<>())
        .def(py::init([](std::string subject_kind,
                         std::string subject_id,
                         std::string predicate,
                         std::string canonical_object_hash) {
            return starling::tom::mentalizing::FactKey{
                std::move(subject_kind),
                std::move(subject_id),
                std::move(predicate),
                std::move(canonical_object_hash),
            };
        }),
        py::arg("subject_kind") = "",
        py::arg("subject_id") = "",
        py::arg("predicate") = "",
        py::arg("canonical_object_hash") = "")
        .def_readwrite("subject_kind",           &starling::tom::mentalizing::FactKey::subject_kind)
        .def_readwrite("subject_id",             &starling::tom::mentalizing::FactKey::subject_id)
        .def_readwrite("predicate",              &starling::tom::mentalizing::FactKey::predicate)
        .def_readwrite("canonical_object_hash",  &starling::tom::mentalizing::FactKey::canonical_object_hash);

    // KnowsResult enum
    py::enum_<starling::tom::mentalizing::KnowsResult>(m, "KnowsResult")
        .value("FullKnowledge", starling::tom::mentalizing::KnowsResult::FullKnowledge)
        .value("NotKnown",      starling::tom::mentalizing::KnowsResult::NotKnown)
        .value("Unknowable",    starling::tom::mentalizing::KnowsResult::Unknowable);

    // SharedFact — read-only
    py::class_<starling::tom::mentalizing::SharedFact>(m, "SharedFact")
        .def_readonly("subject_kind",           &starling::tom::mentalizing::SharedFact::subject_kind)
        .def_readonly("subject_id",             &starling::tom::mentalizing::SharedFact::subject_id)
        .def_readonly("predicate",              &starling::tom::mentalizing::SharedFact::predicate)
        .def_readonly("canonical_object_hash",  &starling::tom::mentalizing::SharedFact::canonical_object_hash)
        .def_readonly("polarity",               &starling::tom::mentalizing::SharedFact::polarity)
        .def_readonly("source_statement_ids",   &starling::tom::mentalizing::SharedFact::source_statement_ids);

    // Misalignment — read-only vectors; confidence_diverges exposed as list of
    // 2-tuples (x_row, y_row) via a property lambda.
    py::class_<starling::tom::mentalizing::Misalignment>(m, "Misalignment")
        .def_readonly("only_x_believes",  &starling::tom::mentalizing::Misalignment::only_x_believes)
        .def_readonly("only_y_believes",  &starling::tom::mentalizing::Misalignment::only_y_believes)
        .def_property_readonly("confidence_diverges",
            [](const starling::tom::mentalizing::Misalignment& m_) {
                py::list result;
                for (const auto& p : m_.confidence_diverges) {
                    result.append(py::make_tuple(p.first, p.second));
                }
                return result;
            });

    // CommonGroundEntry — read-only
    py::class_<starling::tom::CommonGroundEntry>(m, "CommonGroundEntry")
        .def_readonly("id",            &starling::tom::CommonGroundEntry::id)
        .def_readonly("tenant_id",     &starling::tom::CommonGroundEntry::tenant_id)
        .def_readonly("statement_id",  &starling::tom::CommonGroundEntry::statement_id)
        .def_readonly("status",        &starling::tom::CommonGroundEntry::status)
        .def_readonly("parties_json",  &starling::tom::CommonGroundEntry::parties_json)
        .def_readonly("created_at",    &starling::tom::CommonGroundEntry::created_at)
        .def_readonly("updated_at",    &starling::tom::CommonGroundEntry::updated_at);

    // Context — read-only snapshot from perspective_take
    py::class_<starling::tom::Context>(m, "Context")
        .def_readonly("visible_engram_ids",  &starling::tom::Context::visible_engram_ids)
        .def_readonly("target_beliefs",      &starling::tom::Context::target_beliefs)
        .def_readonly("cg",                  &starling::tom::Context::cg);

    // NestingDepthOverflow exception
    py::register_exception<starling::tom::NestingDepthOverflow>(
        m, "NestingDepthOverflow", PyExc_RecursionError);

    // ToMEngine — takes references to adapter/hub/frontier (keep_alive on all).
    py::class_<starling::tom::ToMEngine>(m, "ToMEngine")
        .def(py::init<starling::persistence::SqliteAdapter&,
                      starling::cognizer::CognizerHub&,
                      starling::cognizer::KnowledgeFrontier&>(),
             py::keep_alive<1, 2>(), py::keep_alive<1, 3>(), py::keep_alive<1, 4>(),
             py::arg("adapter"), py::arg("hub"), py::arg("frontier"))
        .def("perspective_take",
             [](const starling::tom::ToMEngine& eng,
                const std::string& target,
                const std::string& tenant,
                const std::string& as_of) {
                 return eng.perspective_take(target, tenant, as_of);
             },
             py::arg("target"), py::arg("tenant"), py::arg("as_of"));

    // Free function bindings for mentalizing primitives

    m.def("what_does_X_believe",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::string& x,
           const std::string& about_y,
           const std::string& tenant,
           const std::string& as_of,
           const std::string& modality_filter) {
            return starling::tom::mentalizing::what_does_X_believe(
                adapter, x, about_y, tenant, as_of, modality_filter);
        },
        py::arg("adapter"), py::arg("x"), py::arg("about_y"),
        py::arg("tenant"), py::arg("as_of"), py::arg("modality_filter") = "",
        "Return all statements held by X about Y. Optional modality_filter.");

    m.def("does_X_know",
        [](starling::persistence::SqliteAdapter& adapter,
           starling::cognizer::KnowledgeFrontier& frontier,
           const std::string& x,
           const starling::tom::mentalizing::FactKey& fact,
           const std::string& tenant,
           const std::string& as_of) {
            return starling::tom::mentalizing::does_X_know(
                adapter, frontier, x, fact, tenant, as_of);
        },
        py::arg("adapter"), py::arg("frontier"), py::arg("x"),
        py::arg("fact"), py::arg("tenant"), py::arg("as_of"),
        "Tri-valued query: FullKnowledge / NotKnown / Unknowable.");

    m.def("find_misalignment",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::string& x,
           const std::string& y,
           const std::string& subject_kind,
           const std::string& subject_id,
           const std::string& tenant,
           const std::string& as_of) {
            return starling::tom::mentalizing::find_misalignment(
                adapter, x, y, subject_kind, subject_id, tenant, as_of);
        },
        py::arg("adapter"), py::arg("x"), py::arg("y"),
        py::arg("subject_kind"), py::arg("subject_id"),
        py::arg("tenant"), py::arg("as_of"),
        "Find belief misalignments between cognizers X and Y.");

    m.def("shared_with",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::vector<std::string>& members,
           const std::string& tenant,
           const std::string& as_of) {
            return starling::tom::mentalizing::shared_with(adapter, members, tenant, as_of);
        },
        py::arg("adapter"), py::arg("members"), py::arg("tenant"), py::arg("as_of"),
        "Return facts believed by ALL members.");

    // ── sub-project B: perception → belief (8th primitive) ──
    // StateBelief — read-only POD result of what_does_X_think.
    py::class_<starling::tom::mentalizing::StateBelief>(m, "StateBelief")
        .def_readonly("has_belief",      &starling::tom::mentalizing::StateBelief::has_belief)
        .def_readonly("state_dim",       &starling::tom::mentalizing::StateBelief::state_dim)
        .def_readonly("state_value",     &starling::tom::mentalizing::StateBelief::state_value)
        .def_readonly("source_event_id", &starling::tom::mentalizing::StateBelief::source_event_id)
        .def_readonly("is_stale",        &starling::tom::mentalizing::StateBelief::is_stale);

    m.def("what_does_X_think",
        [](starling::persistence::SqliteAdapter& adapter,
           starling::cognizer::KnowledgeFrontier& frontier,
           const std::string& x, const std::string& theme,
           const std::string& tenant, const std::string& as_of,
           const std::string& observer) {
            return starling::tom::mentalizing::what_does_X_think(
                adapter, frontier, x, theme, tenant, as_of, observer);
        },
        py::arg("adapter"), py::arg("frontier"), py::arg("x"), py::arg("theme"),
        py::arg("tenant"), py::arg("as_of"), py::arg("observer") = "",
        "First/second-order: X's last-perceived state of a theme (possibly stale).");

    m.def("what_does_X_think_chain",
        [](starling::persistence::SqliteAdapter& adapter,
           starling::cognizer::KnowledgeFrontier& frontier,
           const std::vector<std::string>& chain, const std::string& theme,
           const std::string& tenant, const std::string& as_of) {
            return starling::tom::mentalizing::what_does_X_think_chain(
                adapter, frontier, chain, theme, tenant, as_of);
        },
        py::arg("adapter"), py::arg("frontier"), py::arg("chain"), py::arg("theme"),
        py::arg("tenant"), py::arg("as_of"),
        "Arbitrary multi-order: holder cN's last-perceived state among events all "
        "chain members perceived (chain=[c1..cN]). Returns a StateBelief.");

    py::class_<starling::tom::mentalizing::CommonKnowledgeResult>(m, "CommonKnowledgeResult")
        .def_readonly("is_ck",                 &starling::tom::mentalizing::CommonKnowledgeResult::is_ck)
        .def_readonly("ck_value",              &starling::tom::mentalizing::CommonKnowledgeResult::ck_value)
        .def_readonly("establishing_event_id", &starling::tom::mentalizing::CommonKnowledgeResult::establishing_event_id);

    m.def("is_common_knowledge",
        [](starling::persistence::SqliteAdapter& adapter,
           starling::cognizer::KnowledgeFrontier& frontier,
           // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
           const std::vector<std::string>& group, const std::string& theme,
           const std::string& tenant, const std::string& as_of) {
            py::gil_scoped_release release;
            return starling::tom::mentalizing::is_common_knowledge(
                adapter, frontier, group, theme, tenant, as_of);
        },
        py::arg("adapter"), py::arg("frontier"), py::arg("group"), py::arg("theme"),
        py::arg("tenant"), py::arg("as_of"),
        "Common knowledge among a group: is the theme's current state co-witnessed by "
        "ALL of G (public)? Returns a CommonKnowledgeResult.");

    py::class_<starling::tom::mentalizing::MentalState>(m, "MentalState")
        .def_readonly("beliefs",     &starling::tom::mentalizing::MentalState::beliefs)
        .def_readonly("knowledge",   &starling::tom::mentalizing::MentalState::knowledge)
        .def_readonly("desires",     &starling::tom::mentalizing::MentalState::desires)
        .def_readonly("intentions",  &starling::tom::mentalizing::MentalState::intentions)
        .def_readonly("commitments", &starling::tom::mentalizing::MentalState::commitments)
        .def_readonly("preferences", &starling::tom::mentalizing::MentalState::preferences);

    m.def("mental_state_of",
        [](starling::persistence::SqliteAdapter& adapter, const std::string& x,
           const std::string& tenant, const std::string& as_of) {
            starling::tom::mentalizing::MentalState out;
            { py::gil_scoped_release release;
              out = starling::tom::mentalizing::mental_state_of(adapter, x, tenant, as_of); }
            return out;
        },
        py::arg("adapter"), py::arg("x"), py::arg("tenant"), py::arg("as_of"),
        "X's full mental state grouped by attitude (beliefs/knowledge/desires/intentions/"
        "commitments/preferences).");

    // ── appraisal-theory emotion ──
    py::class_<starling::tom::mentalizing::EmotionAppraisal>(m, "EmotionAppraisal")
        .def_readonly("cognizer",        &starling::tom::mentalizing::EmotionAppraisal::cognizer)
        .def_readonly("emotion",         &starling::tom::mentalizing::EmotionAppraisal::emotion)
        .def_readonly("goal_congruence", &starling::tom::mentalizing::EmotionAppraisal::goal_congruence)
        .def_readonly("agency",          &starling::tom::mentalizing::EmotionAppraisal::agency)
        .def_readonly("desire",          &starling::tom::mentalizing::EmotionAppraisal::desire)
        .def_readonly("outcome_value",   &starling::tom::mentalizing::EmotionAppraisal::outcome_value);

    m.def("appraise_emotion",
        [](starling::persistence::SqliteAdapter& adapter, const std::string& x,
           const std::string& tenant, const std::string& as_of) {
            std::vector<starling::tom::mentalizing::EmotionAppraisal> out;
            { py::gil_scoped_release release;
              out = starling::tom::mentalizing::appraise_emotion(adapter, x, tenant, as_of); }
            return out;
        },
        py::arg("adapter"), py::arg("x"), py::arg("tenant"), py::arg("as_of"),
        "Appraisal-theory emotion from X's desire vs the actual outcome.");

    // ── SP-B: faux-pas detection ──
    py::class_<starling::tom::mentalizing::FauxPasCandidate>(m, "FauxPasCandidate")
        .def_readonly("ignorant",     &starling::tom::mentalizing::FauxPasCandidate::ignorant)
        .def_readonly("theme",        &starling::tom::mentalizing::FauxPasCandidate::theme)
        .def_readonly("state_dim",    &starling::tom::mentalizing::FauxPasCandidate::state_dim)
        .def_readonly("stale_value",  &starling::tom::mentalizing::FauxPasCandidate::stale_value)
        .def_readonly("actual_value", &starling::tom::mentalizing::FauxPasCandidate::actual_value)
        .def_readonly("who_knows",    &starling::tom::mentalizing::FauxPasCandidate::who_knows);

    m.def("detect_faux_pas",
        [](starling::persistence::SqliteAdapter& adapter,
           starling::cognizer::KnowledgeFrontier& frontier,
           const std::string& tenant, const std::string& as_of) {
            std::vector<starling::tom::mentalizing::FauxPasCandidate> out;
            { py::gil_scoped_release release;
              out = starling::tom::mentalizing::detect_faux_pas(adapter, frontier, tenant, as_of); }
            return out;
        },
        py::arg("adapter"), py::arg("frontier"), py::arg("tenant"), py::arg("as_of"),
        "Faux-pas preconditions: per-event stale-view asymmetries "
        "(ignorant + theme/state_dim/stale_value/actual_value + who_knows).");

    // ── P3.a2: mentalizing 后三 API + 二阶生产端 ──
    // Phase 5: ChainLevel = one unwrapped level of the nested-belief chain.
    py::class_<starling::tom::mentalizing::ChainLevel>(m, "ChainLevel")
        .def_readonly("level",        &starling::tom::mentalizing::ChainLevel::level)
        .def_readonly("holder_id",    &starling::tom::mentalizing::ChainLevel::holder_id)
        .def_readonly("subject_id",   &starling::tom::mentalizing::ChainLevel::subject_id)
        .def_readonly("predicate",    &starling::tom::mentalizing::ChainLevel::predicate)
        .def_readonly("object_kind",  &starling::tom::mentalizing::ChainLevel::object_kind)
        .def_readonly("object_value", &starling::tom::mentalizing::ChainLevel::object_value)
        .def_readonly("id",           &starling::tom::mentalizing::ChainLevel::id);

    py::class_<starling::tom::mentalizing::NestedBelief>(m, "NestedBelief")
        .def_readonly("outer", &starling::tom::mentalizing::NestedBelief::outer)
        .def_readonly("inner", &starling::tom::mentalizing::NestedBelief::inner)
        .def_readonly("chain", &starling::tom::mentalizing::NestedBelief::chain);

    m.def("what_does_X_think_Y_believes",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::string& x, const std::string& y,
           const std::string& tenant, const std::string& as_of, int max_unwrap,
           bool include_volatile, bool use_holder_cutoff) {
            std::vector<starling::tom::mentalizing::NestedBelief> out;
            {   // recursive SQL — release the GIL around the query.
                py::gil_scoped_release release;
                out = starling::tom::mentalizing::what_does_X_think_Y_believes(
                    adapter, x, y, tenant, as_of, max_unwrap, include_volatile,
                    use_holder_cutoff);
            }
            return out;
        },
        py::arg("adapter"), py::arg("x"), py::arg("y"),
        py::arg("tenant"), py::arg("as_of"),
        py::arg("max_unwrap") =
            starling::tom::nesting_depth_writer::kDefaultMaxNestingDepth,
        py::arg("include_volatile") = false,
        py::arg("use_holder_cutoff") = false,
        "Second-order: nested beliefs X holds about Y. .inner is the immediate "
        "inner; .chain unwraps the full N-deep chain to the depth-0 leaf.");

    py::class_<starling::tom::mentalizing::PredictionBasis>(m, "PredictionBasis")
        .def_readonly("beliefs",     &starling::tom::mentalizing::PredictionBasis::beliefs)
        .def_readonly("preferences", &starling::tom::mentalizing::PredictionBasis::preferences)
        .def_readonly("commitments", &starling::tom::mentalizing::PredictionBasis::commitments);

    m.def("predict_X_would",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::string& x, const std::string& situation,
           const std::string& tenant, const std::string& as_of) {
            return starling::tom::mentalizing::predict_X_would(
                adapter, x, situation, tenant, as_of);
        },
        py::arg("adapter"), py::arg("x"), py::arg("situation"),
        py::arg("tenant"), py::arg("as_of"),
        "Auditable prediction basis (beliefs/preferences/commitments).");

    py::class_<starling::tom::mentalizing::CommitmentFact>(m, "CommitmentFact")
        .def_readonly("stmt",     &starling::tom::mentalizing::CommitmentFact::stmt)
        .def_readonly("state",    &starling::tom::mentalizing::CommitmentFact::state)
        .def_readonly("deadline", &starling::tom::mentalizing::CommitmentFact::deadline);

    m.def("who_committed",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::string& about,
           const std::string& tenant, const std::string& as_of) {
            return starling::tom::mentalizing::who_committed(adapter, about, tenant, as_of);
        },
        py::arg("adapter"), py::arg("about"), py::arg("tenant"), py::arg("as_of"),
        "Open commitments whose object mentions `about`.");

    m.def("who_committed_visible",
        [](starling::persistence::SqliteAdapter& adapter,
           starling::cognizer::KnowledgeFrontier& frontier,
           const std::string& holder, const std::string& about,
           const std::string& tenant, const std::string& as_of,
           bool include_volatile, bool use_holder_cutoff) {
            std::vector<starling::tom::mentalizing::CommitmentFact> out;
            {
                py::gil_scoped_release release;
                out = starling::tom::mentalizing::who_committed_visible(
                    adapter, frontier, holder, about, tenant, as_of,
                    include_volatile, use_holder_cutoff);
            }
            return out;
        },
        py::arg("adapter"), py::arg("frontier"), py::arg("holder"),
        py::arg("about"), py::arg("tenant"), py::arg("as_of"),
        py::arg("include_volatile") = true,
        py::arg("use_holder_cutoff") = false,
        "Open commitments visible from holder's frontier perspective.");

    py::class_<starling::tom::second_order::Outcome>(m, "SecondOrderOutcome")
        .def_readonly("persisted",       &starling::tom::second_order::Outcome::persisted)
        .def_readonly("stmt_id",         &starling::tom::second_order::Outcome::stmt_id)
        .def_readonly("reason",          &starling::tom::second_order::Outcome::reason)
        .def_readonly("persisted_count", &starling::tom::second_order::Outcome::persisted_count)
        .def_readonly("stmt_ids",        &starling::tom::second_order::Outcome::stmt_ids);

    m.def("persist_meta_belief",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::string& tenant, const std::string& partner,
           const std::string& nested_stmt_id, const std::string& as_of) {
            auto& conn = adapter.connection();
            starling::persistence::TransactionGuard tx(conn);
            auto out = starling::tom::second_order::persist_meta_belief(
                conn, tenant, partner, nested_stmt_id, as_of);
            tx.commit();
            return out;
        },
        py::arg("adapter"), py::arg("tenant"), py::arg("partner"),
        py::arg("nested_stmt_id"), py::arg("as_of"),
        "Explicit depth-2 meta-belief persist, gated by ToMDepthEstimator order>=2.");

    m.def("tom_depth_estimate",
        [](starling::persistence::SqliteAdapter& adapter,
           const std::string& partner, const std::string& tenant,
           const std::string& as_of) {
            return starling::tom::depth_estimator::estimate(
                adapter.connection(), partner, tenant, as_of);
        },
        py::arg("adapter"), py::arg("partner"), py::arg("tenant"), py::arg("as_of"),
        "Adaptive ToM order estimate (0/1/2) with 1h cache.");

    // TickStats — read-only
    py::class_<starling::tom::belief_tracker::TickStats>(m, "TickStats")
        .def_readonly("events_processed",       &starling::tom::belief_tracker::TickStats::events_processed)
        .def_readonly("frontier_facts_written",  &starling::tom::belief_tracker::TickStats::frontier_facts_written)
        .def_readonly("trust_prior_updates",     &starling::tom::belief_tracker::TickStats::trust_prior_updates)
        .def_readonly("last_seen_updates",       &starling::tom::belief_tracker::TickStats::last_seen_updates)
        .def_readonly("presence_log_writes",     &starling::tom::belief_tracker::TickStats::presence_log_writes)
        .def_readonly("second_order_written",    &starling::tom::belief_tracker::TickStats::second_order_written);

    // belief_tracker_tick — free function for Python consumers
    m.def("belief_tracker_tick",
        [](starling::persistence::SqliteAdapter& adapter, int batch_size) {
            return starling::tom::belief_tracker::tick_one_batch(adapter, batch_size);
        },
        py::arg("adapter"), py::arg("batch_size") = 100,
        "Process one batch of bus events through BeliefTracker. Returns TickStats.");
}

}  // namespace starling::bindings
