#pragma once
#include "starling/persistence/sqlite_adapter.hpp"
#include <functional>
#include <string>
#include <vector>
#include <unordered_set>
namespace starling::security {
using Readers=std::vector<std::string>; // normalized explicit identities; no 64-party ceiling
Readers canonical(Readers readers);
bool covers(const Readers& readers,const Readers& audience);
std::string utc_now();
struct ReaderLabel { Readers readers; std::string valid_from,valid_to; };
// Per-request policy. Caches only within this immutable audience/time snapshot.
// No source, malformed JSON, missing parent, cycles and excessive ancestry deny.
class ReaderPolicy {
public:
 ReaderPolicy(persistence::SqliteAdapter& adapter,std::string tenant,Readers audience,std::string as_of);
 ReaderPolicy(persistence::Connection& conn,std::string tenant,Readers audience,std::string as_of);
 ReaderPolicy(const ReaderPolicy&) = default;
 ReaderPolicy(ReaderPolicy&&) = default;
 ReaderPolicy& operator=(const ReaderPolicy&) = delete;
 ReaderPolicy& operator=(ReaderPolicy&&) = delete;
 ~ReaderPolicy() = default;
 bool engram(const std::string& engram_id) const;
 bool statement(const std::string& statement_id,bool historical=false,bool bound_observed_at=true) const;
 const std::unordered_set<std::string>& frontier() const {return visible_;}
private:
 bool visit(const std::string& statement_id,std::unordered_set<std::string>& path,std::size_t& fuel,bool historical,bool bound_observed_at) const;
 std::reference_wrapper<persistence::Connection> conn_;
 std::string tenant_,as_of_;
 Readers audience_;
 std::unordered_set<std::string> visible_;
};
ReaderLabel statement_label(persistence::SqliteAdapter& adapter,const std::string& tenant,
                            const std::string& statement_id,const std::string& as_of);
Readers engram_readers(persistence::SqliteAdapter& adapter,const std::string& tenant,
                       const std::string& engram_id,const std::string& as_of);
}
