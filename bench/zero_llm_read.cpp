// Standalone cache-only harness: no LLM or HTTP adapter is constructed.
#include "starling/memory/memory_ops.hpp"
#include "starling/crypto/sha256.hpp"
#include "starling/vector/vector_index.hpp"
#include "starling/vector/source_vector_index.hpp"
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <chrono>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace starling;

class CachedEmbedder final : public embedding::EmbeddingAdapter {
    std::map<std::string, std::vector<float>> vectors_;
public:
    explicit CachedEmbedder(const std::string& cache, const Json& questions) {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(cache.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            throw std::runtime_error("cache open failed");
        }
        for (const auto& question : questions) {
            const auto text = question.at("question").get<std::string>();
            const auto key = crypto::sha256_hex(Json::array({model(), dim(), text}).dump(-1, ' ', false));
            sqlite3_stmt* stmt = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT response FROM cache WHERE k=?1", -1, &stmt, nullptr) != SQLITE_OK) {
                throw std::runtime_error("cache prepare failed");
            }
            sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) != SQLITE_ROW) { throw std::runtime_error("cache miss; no fallback exists"); }
            const auto* bytes = static_cast<const char*>(sqlite3_column_blob(stmt, 0));
            const auto size = static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0));
            vectors_[text] = Json::parse(bytes, bytes + size).at("data").at(0).at("embedding").get<std::vector<float>>();
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db);
    }
    embedding::EmbeddingResult embed(std::string_view text) override {
        return {vectors_.at(std::string(text)), dim(), model()};
    }
    int dim() const override { return 1024; }
    std::string model() const override { return "text-embedding-v4"; }
};

struct Profile {
    std::map<std::string, double> milliseconds;
    std::map<std::string, int> calls;
    static int trace(unsigned event, void* opaque, void* statement, void* elapsed) {
        if (event != SQLITE_TRACE_PROFILE) return 0;
        auto& profile = *static_cast<Profile*>(opaque);
        const std::string sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        std::string stage = "metadata_other";
        if (sql.find("FROM source_unit_vectors") != std::string::npos) stage = "source_scan";
        else if (sql.find("FROM statement_vectors") != std::string::npos) stage = "statement_scan";
        else if (sql.find("SELECT payload_inline, created_at") != std::string::npos) stage = "payload_load_parse_verify";
        profile.milliseconds[stage] += static_cast<double>(*static_cast<sqlite3_uint64*>(elapsed)) / 1e6;
        ++profile.calls[stage];
        return 0;
    }
};

struct Components {
    std::unique_ptr<persistence::SqliteAdapter> adapter;
    vector::SqliteBlobVectorIndex statements;
    vector::SqliteSourceVectorIndex sources;
    retrieval::SemanticRetriever semantic;
    retrieval::RetrievalPlanner planner;
    Components(const std::string& database, CachedEmbedder& embedder, bool memory_copy = false)
        : adapter(memory_copy ? persistence::SqliteAdapter::open(":memory:")
                              : persistence::SqliteAdapter::open_read_only(database, persistence::ReadOnlyFreeze::Shared)),
          semantic(*adapter, embedder, statements), planner(*adapter, semantic) {
        if (memory_copy) {
            auto source = persistence::Connection::open_read_only(database);
            auto* backup = sqlite3_backup_init(adapter->connection().raw(), "main", source.raw(), "main");
            if (!backup) throw std::runtime_error("memory snapshot init failed");
            const auto result = sqlite3_backup_step(backup, -1);
            const auto finish = sqlite3_backup_finish(backup);
            if (result != SQLITE_DONE || finish != SQLITE_OK) throw std::runtime_error("memory snapshot failed");
        }
    }
};

int main(int argc, char** argv) {
    try {
        if (argc != 5) throw std::runtime_error("usage: bench questions cache output cold|hot|profile");
        std::ifstream input(argv[1]); Json questions; input >> questions;
        CachedEmbedder embedder(argv[2], questions);
        std::ofstream output(argv[3]);
        const std::string mode(argv[4]);
        std::unique_ptr<Components> parts;
        std::unique_ptr<Components> verification;
        std::string database;
        std::string previous_verification_database;
        for (const auto& item : questions) {
            const auto db = item.at("db").get<std::string>();
            if (mode == "cold" || !parts || database != db) {
                parts = std::make_unique<Components>(db, embedder); database = db;
            }
            // converse_prepare has a write-admission gate even though its
            // context is a read result. Verify on RAM-only snapshots, keeping
            // every on-disk benchmark library read-only.
            if (!verification || previous_verification_database != db) {
                verification = std::make_unique<Components>(db, embedder, true);
                previous_verification_database = db;
            }
            retrieval::PlannerQuery query;
            query.tenant_id = "default"; query.querier = "user";
            query.as_of_iso8601 = "2099-01-01T00:00:00Z";
            query.text = item.at("question").get<std::string>(); query.k = 10;
            const auto seed = crypto::sha256_hex(query.tenant_id + "|" + query.as_of_iso8601 + "|" + query.text);
            query.trace_id = "conv-" + seed.substr(0, 16); query.query_id = "convq-" + seed.substr(16, 16);
            retrieval::SourceLaneDeps deps;
            deps.index = &parts->sources; deps.embedder = &embedder; deps.dim = 1024;
            deps.model = embedder.model(); deps.tau_source = 0.56;
            deps.k_source = 30; deps.k_max = 200; deps.chunk_byte_budget = 32000;
            query.source_lane = deps;
            memoryops::ConverseParams params;
            params.tenant_id = query.tenant_id; params.holder_id = query.querier;
            params.created_at_iso8601 = query.as_of_iso8601; params.message = query.text;
            params.recall_k = query.k; params.source_lane = deps;
            params.adapter_name = "beam_eval"; params.source_prefix = "beam-eval-";
            if (mode == "hot") (void)parts->planner.run(query);
            Profile profile;
            if (mode == "profile") sqlite3_trace_v2(parts->adapter->connection().raw(), SQLITE_TRACE_PROFILE, &Profile::trace, &profile);
            const auto begin = Clock::now();
            const auto plan = parts->planner.run(query);
            const auto end = Clock::now();
            if (mode == "profile") sqlite3_trace_v2(parts->adapter->connection().raw(), 0, nullptr, nullptr);
            if (!plan.receipt.source_degraded_reason.empty()) throw std::runtime_error(plan.receipt.source_degraded_reason);
            std::vector<double> times;
            times.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
            if (mode == "hot") {
                for (int rep = 0; rep < 2; ++rep) {
                    const auto t = Clock::now(); const auto result = parts->planner.run(query);
                    times.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t).count());
                    if (result.context_pack != plan.context_pack) throw std::runtime_error("hot repetition changed bytes");
                }
            }
            auto verification_params = params;
            auto verification_deps = deps;
            verification_deps.index = &verification->sources;
            verification_params.source_lane = verification_deps;
            const auto prepared = memoryops::converse_prepare(*verification->adapter, verification->semantic, verification_params);
            if (prepared.context_pack != plan.context_pack) throw std::runtime_error("production prepare/planner mismatch");
            Json entries = Json::array(), sources = Json::array();
            for (const auto& row : plan.entries) entries.push_back({{"id",row.row.id},{"score",row.score}});
            for (const auto& row : plan.source_entries) sources.push_back({{"engram",row.engram_ref},{"clause",row.clause_id},{"score",row.score},{"rrf",row.rrf_score}});
            output << Json{{"key",item.at("key")},{"context_pack",plan.context_pack},
                {"sha256",crypto::sha256_hex(plan.context_pack)},{"entries",entries},{"sources",sources},
                {"milliseconds",times},{"profile_ms",profile.milliseconds},{"profile_calls",profile.calls}}.dump() << '\n';
            output.flush();
        }
        std::cout << "completed " << questions.size() << " cache-only questions; external calls=0\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
