#include "starling/replay/replay_scheduler.hpp"
#include "starling/affect/affect_vector.hpp"
#include "starling/bus/bus_event.hpp"
#include "starling/bus/outbox_writer.hpp"
#include "starling/hippocampus/affect_buffer.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/replay/gist_clustering.hpp"
#include "starling/replay/gist_writer.hpp"
#include "starling/replay/swr_sampler.hpp"
#include "starling/store/sqlite_statement_store.hpp"
#include "starling/vector/vector_index.hpp"   // SqliteBlobVectorIndex for the semantic pass

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <format>
#include <iterator>
#include <map>
#include <cmath>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace starling::replay {

using starling::bus::BusEvent;
using starling::bus::OutboxWriter;
using starling::bus::compute_idempotency_key;
using starling::bus::compute_window_bucket;
using starling::persistence::detail::bind_sv;
using starling::persistence::detail::iso8601_utc;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;
using starling::persistence::TransactionGuard;

namespace {

// 32 random hex chars — same pattern as cognizer_hub.cpp random_hex_32()
std::string random_hex_32() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    const std::uint64_t a = rng();
    const std::uint64_t b = rng();
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(a),
                  static_cast<unsigned long long>(b));
    return std::string(buf, 32);
}

// Minimal JSON string escaping (keys/values are controlled; no control chars expected)
std::string json_str(std::string_view sv) {
    std::string out;
    out.reserve(sv.size() + 2);
    out.push_back('"');
    for (char c : sv) {
        if (c == '"')  { out += "\\\""; }
        else if (c == '\\') { out += "\\\\"; }
        else { out.push_back(c); }
    }
    out.push_back('"');
    return out;
}

// Build + append a BusEvent with no causation parent (replay is a root action)
void emit_event(
    persistence::Connection& conn,
    std::string_view event_type,
    std::string_view primary_id,
    std::string_view aggregate_id,
    std::string_view tenant_id,
    std::string payload_json)
{
    BusEvent ev;
    ev.tenant_id    = std::string(tenant_id);
    ev.event_type   = std::string(event_type);
    ev.primary_id   = std::string(primary_id);
    ev.aggregate_id = std::string(aggregate_id);
    // No causation parent — replay events are roots.
    const std::string window_bucket =
        compute_window_bucket(event_type, std::chrono::system_clock::now());
    const std::string canonical_key =
        std::string(tenant_id) + ":" + std::string(primary_id);
    ev.idempotency_key = compute_idempotency_key(
        event_type, aggregate_id, canonical_key,
        /*causation_root=*/"", window_bucket);
    ev.payload_json = std::move(payload_json);
    OutboxWriter ow(conn);
    ow.append(ev);
}

// Helper: query a single int column
int query_int(sqlite3* db, const char* sql) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) return 0;
    StmtHandle h(raw);
    if (sqlite3_step(h.get()) != SQLITE_ROW) return 0;
    return sqlite3_column_int(h.get(), 0);
}

struct StmtRow {
    std::string id;
    std::string holder_id;
    std::string tenant_id;
    double      salience = 0.0;
    std::string last_replayed;
    double      affect_arousal = 0.0;
    std::string provenance;
    int64_t     replay_count = 0;
    int         derived_depth = 0;
    int         replay_count_int = 0;
};

// Sample VOLATILE statements with provenance in ('user_input','tom_inferred'), limit N
// Cast-free TEXT read. cppcoreguidelines-pro-type-reinterpret-cast fires on the
// gate's changed lines; the [first,last) iterator-range ctor + std::next avoids
// both the reinterpret_cast and explicit pointer arithmetic. NULL column → "".
std::string col_text(sqlite3_stmt* stmt, int idx) {
    const unsigned char* ptr = sqlite3_column_text(stmt, idx);
    if (ptr == nullptr) {
        return {};
    }
    std::string value(ptr, std::next(ptr, sqlite3_column_bytes(stmt, idx)));
    return value;
}

// #38-C fix: seed the OFFLINE NORM scan from SETTLED (consolidated) beliefs. The
// volatile batch (sample_volatile) is empty in the real flow because remember()
// consolidates synchronously via the post-write online pump, so the clustering —
// which gist_clustering.cpp:85 says builds norms "only from SETTLED beliefs" —
// never had seeds. This lean id+tenant sampler supplies them. No SWR weighting
// (we only need candidate (predicate, canonical_object_hash) keys); excludes
// consolidation_abstract so a gist never seeds another gist. The rows are cluster
// SEEDS only — already consolidated, never re-compressed. Most-recently-updated
// first so a bounded N favors fresh beliefs.
std::vector<StmtRow> sample_consolidated(sqlite3* db_handle, int limit) {
    const char* sql =
        "SELECT id, tenant_id FROM statements "
        "WHERE consolidation_state='consolidated' "
        "  AND provenance != 'consolidation_abstract' "
        "ORDER BY updated_at DESC LIMIT ?";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db_handle, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return {};
    }
    StmtHandle handle(raw);
    sqlite3_bind_int(handle.get(), 1, limit);
    std::vector<StmtRow> rows;
    while (sqlite3_step(handle.get()) == SQLITE_ROW) {
        StmtRow row;
        row.id = col_text(handle.get(), 0);
        row.tenant_id = col_text(handle.get(), 1);
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<StmtRow> sample_volatile(sqlite3* database, int limit, std::string_view now_iso,
                                     const ReplaySamplingConfig& config) {
    // Bucket the whole eligible history BEFORE filtering volatile. op_compress
    // removes candidates but must not move the decile boundaries each round.
    const char* sql =
        "WITH history AS (SELECT *, NTILE(?1) OVER (ORDER BY rowid) AS decile "
        "FROM statements WHERE provenance IN ('user_input','tom_inferred')) "
        "SELECT id,holder_id,tenant_id,salience,last_replayed,affect_json,"
        "provenance,replay_count,derived_depth,decile,subject_id,predicate,object_value "
        "FROM history WHERE consolidation_state='volatile'";
    sqlite3_stmt* raw=nullptr;
    if (sqlite3_prepare_v2(database, sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(database, "replay bucket prepare");
    }
    StmtHandle h(raw);
    sqlite3_bind_int(raw,1,config.time_buckets);
    std::vector<StmtRow> rows;
    std::vector<int> buckets;
    std::vector<std::set<std::string>> terms;
    std::map<std::pair<std::string, std::string>, std::size_t> document_frequency;
    std::map<std::string,std::size_t> tenant_size;
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(raw)) == SQLITE_ROW) {
        StmtRow r;
        r.id=col_text(raw,0);r.holder_id=col_text(raw,1);r.tenant_id=col_text(raw,2);
        r.salience=sqlite3_column_double(raw,3);r.last_replayed=col_text(raw,4);
        const auto affect_vector = affect::parse_affect_json(col_text(raw, 5));
        r.salience = std::max(r.salience, affect::salience(affect_vector));
        r.affect_arousal = affect_vector.arousal;
        r.provenance = col_text(raw, 6);
        r.replay_count=sqlite3_column_int64(raw,7);r.derived_depth=sqlite3_column_int(raw,8);
        buckets.push_back(sqlite3_column_int(raw,9)-1);
        std::set<std::string> words;
        std::string token;
        const auto text=col_text(raw,10)+" "+col_text(raw,11)+" "+col_text(raw,12);
        for (const char character : text) {
            const auto byte = static_cast<unsigned char>(character);
            if (byte >= 128 || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') ||
                (byte >= 'A' && byte <= 'Z')) {
                token += static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + 32 : byte);
            } else if (!token.empty()) {
                words.insert(token);
                token.clear();
            }
        }
        if (!token.empty()) {
            words.insert(token);
        }
        for (const auto& word : words) {
            ++document_frequency[{r.tenant_id, word}];
        }
        ++tenant_size[r.tenant_id];
        terms.push_back(std::move(words)); rows.push_back(std::move(r));
    }
    if (step_result != SQLITE_DONE) {
        throw make_sqlite_error(database, "replay bucket step");
    }
    sqlite3_stmt* state_raw=nullptr;
    if (sqlite3_prepare_v2(database, "SELECT sample_cursor FROM replay_scheduler_state WHERE id=1",
                           -1, &state_raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(database, "replay cursor prepare");
    }
    StmtHandle state(state_raw);
    if (sqlite3_step(state_raw) != SQLITE_ROW) {
        throw make_sqlite_error(database, "replay cursor missing");
    }
    const auto serial=sqlite3_column_int64(state_raw,0);
    int cursor=static_cast<int>(serial%config.time_buckets);
    std::mt19937_64 rng(config.seed+static_cast<std::uint64_t>(serial));
    std::uniform_real_distribution<double> uniform(std::numeric_limits<double>::min(),1.0);
    std::vector<std::vector<std::pair<double,std::size_t>>> queues(
        static_cast<std::size_t>(config.time_buckets));
    SamplerConfig cfg;
    cfg.w_min=0.000001;
    for(std::size_t i=0;i<rows.size();++i) {
        double novelty=0;
        for (const auto& word : terms[i]) {
            novelty +=
                std::log1p(static_cast<double>(tenant_size[rows[i].tenant_id]) /
                           static_cast<double>(document_frequency.at({rows[i].tenant_id, word})));
        }
        if (!terms[i].empty()) {
            novelty /= static_cast<double>(terms[i].size());
        }
        SamplerInputs in;
        // A nonzero floor plus lexical surprise prevents the observed constant
        // affect/salience data from collapsing priority to rowid order.
        in.salience=0.05+std::clamp(rows[i].salience,0.0,1.0)+0.2*novelty;
        in.last_replayed_iso=rows[i].last_replayed;
        in.affect_arousal=rows[i].affect_arousal;in.provenance=rows[i].provenance;
        in.replay_count=rows[i].replay_count;in.derived_depth=rows[i].derived_depth;
        const double weight = sample_weight(in, cfg, now_iso);
        if (!std::isfinite(weight) || weight <= 0) {
            continue;
        }
        const double key = -std::log(uniform(rng)) / (config.priority_weighting ? weight : 1.0);
        queues[static_cast<std::size_t>(buckets[i])].emplace_back(key,i);
    }
    for (auto& queue : queues) {
        std::sort(queue.begin(), queue.end(),
                  [](const auto& left, const auto& right) { return left > right; });
    }
    std::vector<StmtRow> out;
    int empty=0;
    while(out.size()<static_cast<std::size_t>(limit) && empty<config.time_buckets) {
        auto& queue = queues[static_cast<std::size_t>(cursor)];
        if (!queue.empty()) {
            out.push_back(rows[queue.back().second]);
            queue.pop_back();
            empty = 0;
        } else {
            ++empty;
        }
        cursor=(cursor+1)%config.time_buckets;
    }
    // Store the actual next cursor, including skipped empty buckets; the epoch
    // also changes the reproducible random stream across rounds/restarts.
    const auto next=serial+static_cast<sqlite3_int64>(out.size())+config.time_buckets
        +((cursor-static_cast<int>((serial+static_cast<sqlite3_int64>(out.size()))%config.time_buckets)
           +config.time_buckets)%config.time_buckets);
    sqlite3_stmt* update_raw=nullptr;
    if (sqlite3_prepare_v2(database, "UPDATE replay_scheduler_state SET sample_cursor=? WHERE id=1",
                           -1, &update_raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(database, "replay cursor update prepare");
    }
    StmtHandle update(update_raw);
    sqlite3_bind_int64(update_raw,1,next);
    if (sqlite3_step(update_raw) != SQLITE_DONE) {
        throw make_sqlite_error(database, "replay cursor update");
    }
    return out;
}

// Write a replay_ledger row
// tenant_id:批次只涉及一个租户时记该租户,跨租户批次记 NULL(无法归属单个租户;
// 设置页清空租户时 NULL 行的处理见 memoryops::clear_tenant)。
void write_ledger(sqlite3* db,
                  std::string_view batch_id,
                  std::string_view mode,
                  int sampled_count,
                  std::string_view ops_json,
                  std::string_view now_iso,
                  const std::optional<std::string>& tenant_id) {
    const char* sql =
        "INSERT INTO replay_ledger"
        "(replay_batch_id, mode, sampled_count, ops_applied_json, started_at, finished_at,"
        " tenant_id)"
        " VALUES(?,?,?,?,?,?,?)";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "write_ledger: prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, batch_id);
    bind_sv(h.get(), 2, mode);
    sqlite3_bind_int(h.get(), 3, sampled_count);
    bind_sv(h.get(), 4, ops_json);
    bind_sv(h.get(), 5, now_iso);
    bind_sv(h.get(), 6, now_iso);
    if (tenant_id.has_value()) {
        bind_sv(h.get(), 7, *tenant_id);
    } else {
        sqlite3_bind_null(h.get(), 7);
    }
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "write_ledger: step");
}

// #38-C thresholds: a NORM gist needs >= 3 distinct holders sharing a
// (predicate, canonical_object_hash), each member with replay_count >= 1.
// T=1 (not the eng-review's T=2): op_compress (mark_consolidated) bumps
// replay_count only on the volatile→consolidated transition, so a statement
// tops out at replay_count=1 (once consolidated it is no longer sampled). T=2
// is therefore UNREACHABLE via the live loop — proven by the full-journey
// integration test (tests/python/test_consolidation_journey.py), which formed
// zero gists at T=2. T=1 = "consolidated at least once" = a settled belief,
// which is the right bar for a norm member. (Threshold tuning is v2 scope.)
constexpr GistThresholds kGistThresholds{/*min_distinct_holders=*/3,
                                         /*min_replay_count=*/1};

// Per-tenant NORM detection over the union seed set: (1) exact (predicate, hash) people-
// norm pass; (2) #38-C v2 embedding semantic pass (k-NN) when do_semantic; (3) #38-C v2
// entity pass — cluster by (subject, predicate, hash) over cognizer subjects — when
// do_entity. People-norm + semantic share a claim set; entity is an INDEPENDENT
// aggregation (a belief may feed both a people-norm AND an entity gist — distinct
// statements). Appends proposals (non-null = OFFLINE); returns the candidate count.
int collect_tenant_gist_candidates(
    persistence::Connection& conn, vector::VectorIndex& index, std::string_view tenant_id,
    const std::vector<std::string>& seed_ids, const GistThresholds& thresholds,
    bool do_semantic, bool do_entity, std::vector<GistProposal>* out_proposals,std::string_view as_of)
{
    int candidates = 0;
    const auto clusters = find_norm_gist_clusters(conn, tenant_id, seed_ids, thresholds,false,as_of);
    candidates += static_cast<int>(clusters.size());
    std::set<std::string> claimed;
    for (const auto& cluster : clusters) {
        claimed.insert(cluster.member_ids.begin(), cluster.member_ids.end());
        if (out_proposals != nullptr) {
            out_proposals->push_back({.tenant_id = std::string(tenant_id), .cluster = cluster});
        }
    }
    if (do_semantic) {
        const auto semantic = find_semantic_gist_clusters(
            conn, index, tenant_id, seed_ids, thresholds, claimed,as_of);
        candidates += static_cast<int>(semantic.size());
        for (const auto& cluster : semantic) {
            out_proposals->push_back({.tenant_id = std::string(tenant_id), .cluster = cluster});
        }
    }
    if (do_entity) {
        const auto entity_clusters = find_norm_gist_clusters(
            conn, tenant_id, seed_ids, thresholds, /*by_subject=*/true,as_of);
        candidates += static_cast<int>(entity_clusters.size());
        for (const auto& cluster : entity_clusters) {
            out_proposals->push_back({.tenant_id = std::string(tenant_id), .cluster = cluster});
        }
    }
    return candidates;
}

// Run compress on sampled rows + emit statement.derived per row + return stats
ReplayStats do_compress_and_emit(
    persistence::Connection& conn,
    const std::vector<StmtRow>& rows,
    std::string_view mode,
    std::string_view now_iso,
    std::vector<GistProposal>* out_proposals = nullptr,
    const std::vector<StmtRow>& extra_seed_rows = {},
    const GistThresholds& thresholds = kGistThresholds)
{
    // Nothing to compress AND nothing to seed the NORM scan → no-op.
    if (rows.empty() && extra_seed_rows.empty()) {
        return {};
    }

    ReplayStats stats;
    stats.replay_batch_id = random_hex_32();
    stats.sampled = static_cast<int>(rows.size());

    std::map<std::string, std::vector<std::string>> by_tenant;
    for (const auto& r : rows) {
        by_tenant[r.tenant_id].push_back(r.id);
    }
    // #38-C fix: cluster seeds = the compressed volatile batch UNION the offline
    // consolidated seeds (extra_seed_rows — the OFFLINE idle/sleep paths pass them,
    // online passes none). ONE find_norm_gist_clusters call per tenant over the
    // union: collect_seed_keys dedups the (predicate, canonical_object_hash) keys,
    // so a key carried by BOTH sources is probed once and cannot double-write.
    // extra_seed_rows are SEEDS ONLY — already consolidated, never re-compressed.
    std::map<std::string, std::vector<std::string>> seed_by_tenant = by_tenant;
    for (const auto& row : extra_seed_rows) {
        seed_by_tenant[row.tenant_id].push_back(row.id);
    }

    // Compress the volatile batch first, so each just-compressed row counts as a
    // 'consolidated' member when the NORM scan runs below.
    for (const auto& [tenant_id, ids] : by_tenant) {
        const auto res = op_compress(conn, ids, tenant_id, stats.replay_batch_id);
        stats.compressed += res.affected;
    }

    // Detect NORM-gist candidate clusters per tenant from the union seed set.
    // Read-only. When out_proposals is provided (OFFLINE only) the clusters are
    // collected for the Phase-2 write that runs AFTER this function returns — not
    // inline — so the write never runs in the online/subscriber transaction. The
    // #38-C v2 semantic pass (k-NN over statement_vectors) runs only OFFLINE and only
    // when a similarity_threshold is configured (opt-in); zvec backend is a v2 follow.
    vector::SqliteBlobVectorIndex semantic_index;
    const bool do_semantic =
        (out_proposals != nullptr) && (thresholds.similarity_threshold > 0.0);
    // #38-C v2 entity-gist: a third OFFLINE pass (consensus about a specific entity),
    // opt-in via entity_gist_enabled. OFF by default → no production path forms one.
    const bool do_entity = (out_proposals != nullptr) && thresholds.entity_gist_enabled;
    for (const auto& [tenant_id, seed_ids] : seed_by_tenant) {
        stats.gist_candidates += collect_tenant_gist_candidates(
            conn, semantic_index, tenant_id, seed_ids, thresholds, do_semantic, do_entity,
            out_proposals,now_iso);
    }

    // Emit statement.derived for each compressed stmt
    for (const auto& r : rows) {
        std::ostringstream payload;
        payload << "{\"replay_batch_id\":" << json_str(stats.replay_batch_id)
                << ",\"op\":\"compress\""
                << ",\"mode\":" << json_str(mode)
                << "}";
        try {
            emit_event(conn, "statement.derived",
                       r.id, r.holder_id, r.tenant_id, payload.str());
        } catch (...) {
            // idempotency_key UNIQUE collision — skip duplicate
        }
    }

    // Write ledger
    std::ostringstream ops_json;
    ops_json << "{\"compress\":" << stats.compressed
             << ",\"gist_candidates\":" << stats.gist_candidates << "}";
    // 压缩批与 NORM 种子的并集只落在一个租户上才能把该批次归属给它。
    const std::optional<std::string> ledger_tenant =
        seed_by_tenant.size() == 1 ? std::optional<std::string>(seed_by_tenant.begin()->first)
                                   : std::nullopt;
    write_ledger(conn.raw(), stats.replay_batch_id, mode,
                 stats.sampled, ops_json.str(), now_iso, ledger_tenant);

    return stats;
}

}  // namespace

ReplayScheduler::ReplayScheduler(persistence::SqliteAdapter& adapter, ReplaySamplingConfig config)
    : adapter_(adapter), sampling_config_(config) {
    if (config.time_buckets < 1 || config.time_buckets > 100) {
        throw std::invalid_argument("invalid replay bucket count");
    }
    (void)adapter_;  // held for future use (background-thread mode, M0.9+)
}

int ReplayScheduler::enforce_oscillation_guard(persistence::Connection& conn) {
    sqlite3* db = conn.raw();

    // Collect affected ids BEFORE updating so we can emit per-id
    // #38-C: never force-consolidate an ungated NORM gist. A gist must only
    // enter 'consolidated' via Phase-4 gating (verification pass); the
    // oscillation guard is for ordinary churning beliefs. (Gists are not replay-
    // sampled so replay_count stays 0 today, but fence explicitly — this is the
    // load-bearing "an ungated gist never auto-consolidates" invariant.)
    const char* sel_sql =
        "SELECT id, holder_id, tenant_id, replay_count FROM statements "
        "WHERE replay_count >= 5 "
        "  AND consolidation_state IN ('volatile','replaying_consolidating') "
        "  AND provenance != 'consolidation_abstract'";
    sqlite3_stmt* sel_raw = nullptr;
    if (sqlite3_prepare_v2(db, sel_sql, -1, &sel_raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "enforce_oscillation_guard: prepare SELECT");
    StmtHandle hsel(sel_raw);

    struct Affected { std::string id, holder_id, tenant_id; int replay_count; };
    std::vector<Affected> affected;
    while (sqlite3_step(hsel.get()) == SQLITE_ROW) {
        Affected a;
        a.id         = reinterpret_cast<const char*>(sqlite3_column_text(hsel.get(), 0));
        a.holder_id  = reinterpret_cast<const char*>(sqlite3_column_text(hsel.get(), 1));
        a.tenant_id  = reinterpret_cast<const char*>(sqlite3_column_text(hsel.get(), 2));
        a.replay_count = sqlite3_column_int(hsel.get(), 3);
        affected.push_back(std::move(a));
    }

    if (affected.empty()) return 0;

    // UPDATE all matching rows —— P3.b1 phase 2:写收编进 StatementStore(同 conn)。
    store::SqliteStatementStore(conn).force_consolidate_pending_review();

    // Emit one consolidation_forced event per affected stmt
    for (const auto& a : affected) {
        std::ostringstream payload;
        payload << "{\"replay_count\":" << a.replay_count
                << ",\"forced_state\":\"consolidated\"}";
        try {
            emit_event(conn, "statement.consolidation_forced",
                       a.id, a.holder_id, a.tenant_id, payload.str());
        } catch (...) {
            // idempotency collision — skip
        }
    }

    return static_cast<int>(affected.size());
}

int ReplayScheduler::sweep_volatile_ttl(persistence::Connection& conn,
                                         std::string_view now_iso) {
    sqlite3* db = conn.raw();

    // Compute cutoff: now_iso minus 7 days (ISO lexical compare works for YYYY-MM-DDTHH:MM:SSZ)
    // Parse now to epoch, subtract 7*86400, reformat.
    // Use swr_sampler's parse pattern inline here.
    int y=0, mo=0, d=0, h=0, mi=0, s=0;
    std::string now_s(now_iso);
    if (std::sscanf(now_s.c_str(), "%d-%d-%dT%d:%d:%dZ", &y,&mo,&d,&h,&mi,&s) != 6)
        return 0;
    std::tm tm{};
    tm.tm_year=y-1900; tm.tm_mon=mo-1; tm.tm_mday=d;
    tm.tm_hour=h; tm.tm_min=mi; tm.tm_sec=s;
    const std::time_t now_epoch = timegm(&tm);
    const std::time_t cutoff_epoch = now_epoch - static_cast<std::time_t>(kVolatileTtlDays) * 86400;
    std::tm cutoff_tm{};
    gmtime_r(&cutoff_epoch, &cutoff_tm);
    const std::string cutoff_iso =
        std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z",
                    cutoff_tm.tm_year + 1900, cutoff_tm.tm_mon + 1, cutoff_tm.tm_mday,
                    cutoff_tm.tm_hour, cutoff_tm.tm_min, cutoff_tm.tm_sec);

    // Collect affected volatile stmts older than cutoff.
    // #38-C: exclude ungated NORM gists — a gist sits volatile+pending_review
    // until Phase-4 gating; the 7-day volatile TTL must not silently archive
    // (destroy) it before review. A gist's own lifecycle (gate / decay-after-
    // gating / forget) is governed by Phase 4, not this ingestion-side TTL.
    const char* sel_sql =
        "SELECT id, holder_id, tenant_id FROM statements "
        "WHERE consolidation_state='volatile' AND created_at < ? "
        "  AND provenance != 'consolidation_abstract'";
    sqlite3_stmt* sel_raw = nullptr;
    if (sqlite3_prepare_v2(db, sel_sql, -1, &sel_raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "sweep_volatile_ttl: prepare SELECT");
    StmtHandle hsel(sel_raw);
    bind_sv(hsel.get(), 1, cutoff_iso);

    struct Expired { std::string id, holder_id, tenant_id; };
    std::vector<Expired> expired;
    while (sqlite3_step(hsel.get()) == SQLITE_ROW) {
        Expired e;
        e.id        = reinterpret_cast<const char*>(sqlite3_column_text(hsel.get(), 0));
        e.holder_id = reinterpret_cast<const char*>(sqlite3_column_text(hsel.get(), 1));
        e.tenant_id = reinterpret_cast<const char*>(sqlite3_column_text(hsel.get(), 2));
        expired.push_back(std::move(e));
    }

    if (expired.empty()) return 0;

    // P3.a3:Affect Buffer 豁免(spec 10_replay:"超 7 天 AND not in Affect
    // Buffer → ARCHIVED")——高 salience 候选不被 TTL 兜底清理,留给 Replay
    // 优先采样。成员集逐租户缓存。
    std::unordered_map<std::string, std::unordered_set<std::string>> buffer_by_tenant;
    auto in_buffer = [&](const Expired& e) {
        auto it = buffer_by_tenant.find(e.tenant_id);
        if (it == buffer_by_tenant.end()) {
            it = buffer_by_tenant.emplace(
                e.tenant_id,
                hippocampus::affect_buffer::member_set(conn, e.tenant_id)).first;
        }
        return it->second.count(e.id) > 0;
    };

    int count = 0;
    for (const auto& e : expired) {
        if (in_buffer(e)) continue;
        // TTL 归档无 updated_at(保真)→ StatementStore。
        const int changed = store::SqliteStatementStore(conn).archive(
            {e.id}, e.tenant_id, "volatile", std::nullopt);
        count += changed;
        if (changed > 0) {
            try {
                emit_event(conn, "statement.archived",
                           e.id, e.holder_id, e.tenant_id,
                           "{\"reason\":\"volatile_ttl_exceeded\"}");
            } catch (...) {
                // idempotency collision — skip
            }
        }
    }
    return count;
}

int ReplayScheduler::run_decay(persistence::Connection& conn,
                                const std::vector<DecayCandidate>& candidates,
                                std::string_view now_iso) {
    if (candidates.empty()) return 0;

    // The statement identity is composite. Deduplicate only exact tenant/id pairs.
    std::vector<DecayCandidate> deduped = candidates;
    std::sort(deduped.begin(), deduped.end());
    deduped.erase(std::unique(deduped.begin(), deduped.end()), deduped.end());

    sqlite3* db = conn.raw();

    // For each candidate, record state before op_decay
    struct CandInfo { std::string id, holder_id, tenant_id, state; };
    std::vector<CandInfo> info;
    info.reserve(deduped.size());
    for (const auto& candidate : deduped) {
        const char* sql =
            "SELECT id, holder_id, tenant_id, consolidation_state "
            "FROM statements WHERE tenant_id=? AND id=?";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) continue;
        StmtHandle h(raw);
        bind_sv(h.get(), 1, candidate.tenant_id);
        bind_sv(h.get(), 2, candidate.stmt_id);
        if (sqlite3_step(h.get()) == SQLITE_ROW) {
            CandInfo ci;
            ci.id        = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 0));
            ci.holder_id = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 1));
            ci.tenant_id = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 2));
            ci.state     = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 3));
            info.push_back(std::move(ci));
        }
    }

    // Group by tenant for op_decay call
    // For M0.8: treat all as same tenant (use each row's tenant_id)
    // Call op_decay per-tenant group
    std::map<std::string, std::vector<std::string>> by_tenant;
    for (const auto& ci : info) {
        if (ci.state == "consolidated") {
            by_tenant[ci.tenant_id].push_back(ci.id);
        }
    }

    int archived = 0;
    for (auto& [tenant_id, ids] : by_tenant) {
        op_decay(conn, ids, tenant_id, now_iso);
    }

    // Now check which ones transitioned to archived
    for (const auto& ci : info) {
        if (ci.state != "consolidated") continue;
        const char* chk_sql =
            "SELECT consolidation_state FROM statements WHERE id=? AND tenant_id=?";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, chk_sql, -1, &raw, nullptr) != SQLITE_OK) continue;
        StmtHandle h(raw);
        bind_sv(h.get(), 1, ci.id);
        bind_sv(h.get(), 2, ci.tenant_id);
        if (sqlite3_step(h.get()) != SQLITE_ROW) continue;
        const std::string new_state =
            reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 0));
        if (new_state == "archived") {
            ++archived;
            try {
                emit_event(conn, "statement.archived",
                           ci.id, ci.holder_id, ci.tenant_id,
                           "{\"reason\":\"decay\"}");
            } catch (...) {
                // idempotency collision — skip
            }
        }
    }
    return archived;
}

ReplayStats ReplayScheduler::run_batch(persistence::Connection& conn, int limit, std::string_view now_iso) {
    if (limit < 1 || limit > 10000) {
        throw std::invalid_argument("invalid replay batch size");
    }
    return do_compress_and_emit(conn, sample_volatile(conn.raw(),limit,now_iso,sampling_config_),"idle",now_iso);
}

ReplayStats ReplayScheduler::tick_online(persistence::Connection& conn,
                                          std::string_view now_iso) {
    sqlite3* db = conn.raw();

    // Read current counter
    int counter = query_int(db,
        "SELECT online_trigger_counter FROM replay_scheduler_state WHERE id=1");
    counter += 1;

    if (counter < kOnlineTrigger) {
        // Just update counter
        const char* upd_sql =
            "UPDATE replay_scheduler_state "
            "SET online_trigger_counter=?, last_updated_at=? "
            "WHERE id=1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, upd_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "tick_online: prepare UPDATE counter");
        StmtHandle h(raw);
        sqlite3_bind_int(h.get(), 1, counter);
        bind_sv(h.get(), 2, now_iso);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(db, "tick_online: UPDATE counter step");
        return {};
    }

    // counter reached kOnlineTrigger — reset and run sampling
    {
        const char* upd_sql =
            "UPDATE replay_scheduler_state "
            "SET online_trigger_counter=0, last_online_run_at=?, last_updated_at=? "
            "WHERE id=1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, upd_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "tick_online: prepare reset counter");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, now_iso);
        bind_sv(h.get(), 2, now_iso);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(db, "tick_online: reset counter step");
    }

    // Sample 1-3 volatile stmts
    auto rows = sample_volatile(db, 3, now_iso, sampling_config_);
    return do_compress_and_emit(conn, rows, "online", now_iso);
}

ReplayStats ReplayScheduler::run_idle(persistence::Connection& conn,
                                       std::string_view now_iso,
                                       extractor::LLMAdapter* gist_llm,
                                       const GistThresholds& gist_cfg) {
    sqlite3* db = conn.raw();
    auto rows = sample_volatile(db, 30, now_iso, sampling_config_);

    // Update scheduler state
    {
        const char* upd_sql =
            "UPDATE replay_scheduler_state "
            "SET last_idle_run_at=?, last_updated_at=? WHERE id=1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, upd_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "run_idle: prepare UPDATE");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, now_iso);
        bind_sv(h.get(), 2, now_iso);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(db, "run_idle: UPDATE step");
    }

    // #38-C Phase 2: offline mode — collect gist candidates, then write them
    // through Bus::write AFTER compression (autocommit context; safe to open a
    // transaction). abstracted = gists actually written this batch.
    std::vector<GistProposal> proposals;
    // #38-C fix: also seed the NORM scan from settled (consolidated) beliefs — the
    // volatile batch is empty in the real flow (remember consolidates synchronously).
    const auto consolidated_seeds = sample_consolidated(db, 30);
    auto stats = do_compress_and_emit(conn, rows, "idle", now_iso, &proposals,
                                      consolidated_seeds, gist_cfg);
    const auto gist_outcome = write_gist_proposals(adapter_, proposals, now_iso, gist_llm,
                                                   gist_cfg.min_confidence);
    stats.abstracted += gist_outcome.written;
    stats.gist_failed += gist_outcome.failed;
    stats.gist_gated += gist_outcome.gated;
    return stats;
}

ReplayStats ReplayScheduler::run_sleep(persistence::Connection& conn,
                                        std::string_view now_iso,
                                        extractor::LLMAdapter* gist_llm,
                                        const GistThresholds& gist_cfg) {
    sqlite3* db = conn.raw();
    auto rows = sample_volatile(db, 200, now_iso, sampling_config_);

    // Update scheduler state
    {
        const char* upd_sql =
            "UPDATE replay_scheduler_state "
            "SET last_sleep_run_at=?, last_updated_at=? WHERE id=1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, upd_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "run_sleep: prepare UPDATE");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, now_iso);
        bind_sv(h.get(), 2, now_iso);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(db, "run_sleep: UPDATE step");
    }

    // #38-C Phase 2/3: offline mode — see run_idle. Sleep sweeps a larger batch.
    std::vector<GistProposal> proposals;
    // #38-C fix: seed the NORM scan from settled (consolidated) beliefs too — sleep
    // sweeps a larger consolidated sample (200) to match its volatile batch size.
    const auto consolidated_seeds = sample_consolidated(db, 200);
    auto stats = do_compress_and_emit(conn, rows, "sleep", now_iso, &proposals,
                                      consolidated_seeds, gist_cfg);
    const auto gist_outcome = write_gist_proposals(adapter_, proposals, now_iso, gist_llm,
                                                   gist_cfg.min_confidence);
    stats.abstracted += gist_outcome.written;
    stats.gist_failed += gist_outcome.failed;
    stats.gist_gated += gist_outcome.gated;
    return stats;
}

}  // namespace starling::replay
