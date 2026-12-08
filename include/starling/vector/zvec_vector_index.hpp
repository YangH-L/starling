#pragma once
// ZvecVectorIndex — zvec(Collection HNSW)后端的 VectorIndex 实现(P3.b1 phase 5,
// STARLING_VECTOR_ZVEC=ON)。仅在该 option 下编译/链接(见 cmake/StarlingZvec.cmake)。
//
// 向量 + tenant 存进 zvec collection(HNSW,metric=COSINE 对齐 SqliteBlobVectorIndex)。
// search_topk 两段:① zvec KNN(tenant 粗过滤 + over-fetch)② SQL 精过滤 scope
// (holder/perspective/visibility) —— 精过滤实时 JOIN statements 取最新 state,
// 逐字对齐 SqliteBlobVectorIndex 的隐私不变式(state/review 变化即时生效,无需向
// zvec 同步 attribute,避免同步滞后导致的隐私泄露),并保证与 SQLite 后端 parity。
//
// 一致性:Vector 是可重建派生投影,从 vector.embedded 事件异步物化(embedding_worker
// 已是异步 SAVEPOINT 路径);zvec collection 持久化在 store_path(独立于 SQLite ACID 锚)。
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "starling/vector/vector_index.hpp"

struct sqlite3;

namespace zvec { class Collection; }

namespace starling::vector {

class ZvecVectorIndex : public VectorIndex {
public:
    // dimension = embedder 维度(collection schema 固定);embedder 热换 = 新 store_path
    // (新 collection)。store_path 已存在则 Open,否则 CreateAndOpen。
    ZvecVectorIndex(const std::string& store_path, int dimension);
    ~ZvecVectorIndex() override;

    void insert(persistence::Connection&, std::string_view stmt_id,
                std::string_view tenant_id, const std::vector<float>& vec) override;
    std::vector<ScoredId> search_topk(persistence::Connection&,
                const std::vector<float>& query, int k, const SearchScope&) override;
    void remove(persistence::Connection&, std::string_view stmt_id,
                std::string_view tenant_id) override;
    std::size_t clear_tenant_external(
        std::string_view tenant_id,
        std::size_t* failed_out = nullptr,
        const std::unordered_set<std::string>* skip_stmt_ids = nullptr) override;

    // Test hook for exercising cap fallback without seeding 65,536 vectors.
    void set_max_fetch_k_for_test(int cap) { max_fetch_k_ = cap; }

    // Internal hooks invoked by SQLite commit/rollback callbacks for outer transactions.
    void on_outer_tx_commit(sqlite3* db) noexcept;
    void on_outer_tx_rollback(sqlite3* db) noexcept;

private:
    struct OuterTxUndoEntry {
        std::string tenant_id;
        std::string stmt_id;
        std::string encoded_pk;
        std::optional<std::vector<float>> prev_scoped_vec;
        bool deleted_bare = false;
        std::optional<std::vector<float>> prev_bare_vec;
    };

    std::mutex write_mu_;
    std::mutex state_mu_;
    std::unordered_map<std::string, std::optional<std::vector<float>>> quarantined_pks_;
    std::unordered_map<std::string, std::unordered_set<std::string>> outer_tx_touched_;
    std::unordered_map<sqlite3*, std::vector<OuterTxUndoEntry>> outer_tx_undos_;
    std::shared_ptr<zvec::Collection> coll_;
    int dim_;
    int max_fetch_k_ = 65536;
    bool has_stmt_id_field_ = false;
};

}  // namespace starling::vector
