#pragma once
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/retrieval/statement_row.hpp"
#include <string>
#include <string_view>
#include <vector>
namespace starling::retrieval {
struct SlotObservation {
    std::string id, tenant_id, holder_id, subject, predicate, value;
    std::string engram_ref, source_text, observed_at;
    std::string polarity="pos";
};
struct SlotType { bool functional=false; std::string dimension, reason; };
struct SupersedesEdge { std::string newer_id,older_id,effective_at,dimension; };
SlotType type_slot(const std::vector<SlotObservation>& observations);
std::vector<SupersedesEdge> build_state_chain(const std::vector<SlotObservation>& observations);
// Explicit projection boundary: only writes left_state_supersedes; never archives
// right-brain statements. Caller supplies evidence-validated observations.
void project_state_chain(persistence::Connection& conn,
                          const std::vector<SlotObservation>& observations);
std::vector<SlotObservation> visible_slot_observations(persistence::SqliteAdapter& adapter,
    const StatementRow& row,std::string_view observer,std::string_view as_of);
std::string state_marker(std::string_view observed_at, std::string_view superseded_at,
                          std::string_view as_of);
}
