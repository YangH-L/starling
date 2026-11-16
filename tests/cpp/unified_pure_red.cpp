
#include "starling/retrieval/state_chain.hpp"
#include <iostream>
using namespace starling::retrieval;
int main() {
 SlotObservation a{"a","default","alice","lease lifetime","has_value","3 hour","e1","Temporary leases expire after 3 hours.","2024-01-01","pos"};
 auto b=a;b.id="b";b.value="2 hour";b.engram_ref="e2";b.observed_at="2024-02-01";b.source_text="Permanent leases expire after 2 hours.";
 bool scope=build_state_chain({a,b}).empty();
 bool tag=state_marker("2024-01-01","2024-02-01","2025-01-01")=="[SUPERSEDED valid_to=2024-02-01]";
 std::cout<<"modifier_guard="<<scope<<" valid_to_tag="<<tag<<"\n";
 return scope&&tag?0:1;
}
