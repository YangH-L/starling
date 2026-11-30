// bind_10_embedding — M0.9/P2.f/P2.d: embedding adapters / vector index / EmbeddingWorker / SemanticRetriever / PatternCompletor
// Split verbatim from bindings/python/module.cpp (original lines 1283-1450).
// Registration order across bind_01..bind_12 mirrors the original file and is
// load-bearing (pybind11 requires base classes registered before derived).

#include <memory>
#include "bind_common.hpp"

#include <utility>
#include "starling/embedding/embedding_adapter.hpp"
#include "starling/embedding/embedding_worker.hpp"
#include "starling/embedding/openai_embedding_adapter.hpp"
#include "starling/vector/vector_index.hpp"
#include "starling/vector/zvec_vector_index.hpp"
#include "starling/retrieval/semantic_retriever.hpp"
#include "starling/retrieval/pattern_completor.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

namespace starling::bindings {

void bind_10_embedding(pybind11::module_& m) {
    using namespace pybind11::literals;
    m.def("embedding_health_json", [](const std::string& path, int dim, const std::string& model, int max_retry) {
        return starling::embedding::frozen_embedding_health(path, dim, model, max_retry).to_json();
    }, py::arg("database"), py::arg("dim"), py::arg("model"), py::arg("max_retry") = 3,
       py::call_guard<py::gil_scoped_release>());

    // ── M0.9: Embedding / Vector / Worker / SemanticRetriever ─────────────

    // Abstract bases (no init) so derived-to-base-ref passing works.
    py::class_<starling::embedding::EmbeddingAdapter>(m, "EmbeddingAdapter")
        // dim() 在基类暴露,使 set_embedder 对所有 embedder(stub/openai)可取维度
        // (向量后端工厂 zvec collection 需固定 dim)。
        .def("dim", &starling::embedding::EmbeddingAdapter::dim)
        .def("model", &starling::embedding::EmbeddingAdapter::model)
        .def("embed",
             [](starling::embedding::EmbeddingAdapter& self, const std::string& text) {
                 return self.embed(text).vector;  // list[float]; len == dim. Real call → connectivity probe.
             },
             py::arg("text"),
             // 真 embedder 网络调用期间释放 GIL(/api/config/test 探测路径)。
             py::call_guard<py::gil_scoped_release>());
    py::class_<starling::vector::VectorIndex>(m, "VectorIndex");

    py::class_<starling::embedding::StubEmbeddingAdapter,
               starling::embedding::EmbeddingAdapter>(m, "StubEmbeddingAdapter")
        .def(py::init<int>(), py::arg("dim") = 8)
        .def("dim", &starling::embedding::StubEmbeddingAdapter::dim)
        .def("model", &starling::embedding::StubEmbeddingAdapter::model)
        .def("fail_next",
             [](starling::embedding::StubEmbeddingAdapter& s, std::string text) {
                 s.fail_next(text);
             },
             py::arg("text"));

    // ----- P2.f: OpenAIEmbeddingAdapter (real embedder for gated evals) -----
    {
        using starling::embedding::OpenAIEmbeddingAdapter;
        py::class_<OpenAIEmbeddingAdapter::Config>(m, "OpenAIEmbeddingConfig")
            .def(py::init<>())
            .def_readwrite("base_url",    &OpenAIEmbeddingAdapter::Config::base_url)
            .def_readwrite("model",       &OpenAIEmbeddingAdapter::Config::model)
            .def_readwrite("dim",         &OpenAIEmbeddingAdapter::Config::dim)
            .def_readwrite("timeout_ms",  &OpenAIEmbeddingAdapter::Config::timeout_ms)
            .def_readwrite("max_retries", &OpenAIEmbeddingAdapter::Config::max_retries)
            .def_static("from_env",       &OpenAIEmbeddingAdapter::Config::from_env);
        py::class_<OpenAIEmbeddingAdapter, starling::embedding::EmbeddingAdapter>(
                m, "OpenAIEmbeddingAdapter")
            .def(py::init<OpenAIEmbeddingAdapter::Config>(), py::arg("config"))
            .def_property_readonly("request_count", &OpenAIEmbeddingAdapter::request_count)
            .def_property_readonly("embed_calls", &OpenAIEmbeddingAdapter::embed_calls)
            .def_property_readonly("batch_calls", &OpenAIEmbeddingAdapter::batch_calls);
    }

    py::class_<starling::vector::SqliteBlobVectorIndex,
               starling::vector::VectorIndex>(m, "SqliteBlobVectorIndex")
        .def(py::init<>());

    // 形态 S §5.2：左脑原文索引。与 VectorIndex 分开的抽象（授权按可见 engram
    // 集合，不按 holder），评测与 planner 接线需要在 Python 侧构造它。
    // 抽象基类只注册类型以便 py::isinstance 与继承判定；对象不持有（与上面
    // VectorIndex 同一写法，仅是本次 diff 新增行需显式忽略未使用告警）。
    [[maybe_unused]] auto source_index_base =
        py::class_<starling::vector::SourceVectorIndex>(m, "SourceVectorIndex");
    py::class_<starling::vector::SqliteSourceVectorIndex,
               starling::vector::SourceVectorIndex>(m, "SqliteSourceVectorIndex")
        .def(py::init<>());

#ifdef STARLING_HAS_ZVEC
    // zvec 后端(STARLING_VECTOR_ZVEC=ON 编译时可用)。构造接 store_path + dimension
    // (collection schema 固定维度);default OFF 构建里此类不注册。
    py::class_<starling::vector::ZvecVectorIndex,
               starling::vector::VectorIndex>(m, "ZvecVectorIndex")
        .def(py::init<const std::string&, int>(),
             py::arg("store_path"), py::arg("dimension"));
#endif

    py::class_<starling::embedding::EmbeddingStats>(m, "EmbeddingStats")
        .def_readonly("embedded",         &starling::embedding::EmbeddingStats::embedded)
        .def_readonly("failed",           &starling::embedding::EmbeddingStats::failed)
        .def_readonly("overlaps_created", &starling::embedding::EmbeddingStats::overlaps_created)
        .def_readonly("source_embedded",  &starling::embedding::EmbeddingStats::source_embedded)
        .def_readonly("source_failed",    &starling::embedding::EmbeddingStats::source_failed);

    // EmbeddingWorker holds REFERENCES to adapter/embedder/index — keep_alive on
    // all three (without it you get a use-after-free).
    py::class_<starling::embedding::EmbeddingWorker>(m, "EmbeddingWorker")
        .def(py::init<starling::persistence::SqliteAdapter&,
                      starling::embedding::EmbeddingAdapter&,
                      starling::vector::VectorIndex&>(),
             py::keep_alive<1, 2>(), py::keep_alive<1, 3>(), py::keep_alive<1, 4>(),
             py::arg("adapter"), py::arg("embedder"), py::arg("index"))
        // 带左脑 source 分支的构造：source_index 同样必须 keep_alive（worker 只存指针）。
        .def(py::init([](starling::persistence::SqliteAdapter& adapter,
                         starling::embedding::EmbeddingAdapter& embedder,
                         starling::vector::VectorIndex& index,
                         starling::vector::SourceVectorIndex& source_index) {
                 // 返回 unique_ptr：pybind11 接管所有权；裸 `new` 会触发
                 // cppcoreguidelines-owning-memory。
                 return std::make_unique<starling::embedding::EmbeddingWorker>(
                     adapter, embedder, index,
                     starling::embedding::WorkerConfig(),
                     &source_index);
             }),
             py::keep_alive<1, 2>(), py::keep_alive<1, 3>(), py::keep_alive<1, 4>(),
             py::keep_alive<1, 5>(),
             py::arg("adapter"), py::arg("embedder"), py::arg("index"),
             py::arg("source_index"))
        .def("health_json", [](starling::embedding::EmbeddingWorker& s) {
            return s.health(s.connection()).to_json();
        }, py::call_guard<py::gil_scoped_release>())
        .def("tick_one_batch",
             [](starling::embedding::EmbeddingWorker& s, std::string now) {
                 return s.tick_one_batch(s.connection(), now);
             },
             py::arg("now_iso"),
             // 批量嵌入逐条走网络:释放 GIL,手动 Tick 期间面板不冻结。
             py::call_guard<py::gil_scoped_release>());

    py::class_<starling::retrieval::SemanticRetrieverParams>(
            m, "SemanticRetrieverParams")
        .def(py::init([](std::string tenant_id, std::string holder_id,
                         std::string holder_perspective, std::string query_text,
                         int top_k, std::string trace_id, std::string query_id,
                         bool include_volatile,
                         std::vector<std::string> audience_parties,
                         std::string as_of_iso8601,
                         bool enforce_reader_policy,
                         bool bound_statements_by_as_of,
                         bool historical) {
            starling::retrieval::SemanticRetrieverParams p;
            p.tenant_id = std::move(tenant_id);
            p.holder_id = std::move(holder_id);
            p.holder_perspective = std::move(holder_perspective);
            p.query_text = std::move(query_text);
            p.k = top_k;
            p.trace_id = std::move(trace_id);
            p.query_id = std::move(query_id);
            p.include_volatile = include_volatile;
            p.audience_parties = std::move(audience_parties);
            p.as_of_iso8601 = std::move(as_of_iso8601);
            p.enforce_reader_policy = enforce_reader_policy;
            p.bound_statements_by_as_of = bound_statements_by_as_of;
            p.historical = historical;
            return p;
        }),
        py::arg("tenant_id") = "",
        py::arg("holder_id") = "",
        py::arg("holder_perspective") = "",
        py::arg("query_text") = "",
        py::arg("k") = 10,
        py::arg("trace_id") = "",
        py::arg("query_id") = "",
        py::arg("include_volatile") = false,
        py::arg("audience_parties") = std::vector<std::string>{},
        py::arg("as_of_iso8601") = "",
        py::arg("enforce_reader_policy") = false,
        py::arg("bound_statements_by_as_of") = true,
        py::arg("historical") = false)
        .def_readwrite("tenant_id",                 &starling::retrieval::SemanticRetrieverParams::tenant_id)
        .def_readwrite("holder_id",                 &starling::retrieval::SemanticRetrieverParams::holder_id)
        .def_readwrite("holder_perspective",        &starling::retrieval::SemanticRetrieverParams::holder_perspective)
        .def_readwrite("query_text",                &starling::retrieval::SemanticRetrieverParams::query_text)
        .def_readwrite("k",                         &starling::retrieval::SemanticRetrieverParams::k)
        .def_readwrite("trace_id",                  &starling::retrieval::SemanticRetrieverParams::trace_id)
        .def_readwrite("query_id",                  &starling::retrieval::SemanticRetrieverParams::query_id)
        .def_readwrite("include_volatile",          &starling::retrieval::SemanticRetrieverParams::include_volatile)
        .def_readwrite("audience_parties",          &starling::retrieval::SemanticRetrieverParams::audience_parties)
        .def_readwrite("as_of_iso8601",             &starling::retrieval::SemanticRetrieverParams::as_of_iso8601)
        .def_readwrite("enforce_reader_policy",     &starling::retrieval::SemanticRetrieverParams::enforce_reader_policy)
        .def_readwrite("bound_statements_by_as_of", &starling::retrieval::SemanticRetrieverParams::bound_statements_by_as_of)
        .def_readwrite("historical",                &starling::retrieval::SemanticRetrieverParams::historical);

    py::class_<starling::retrieval::SemanticScored>(m, "SemanticScored")
        .def_readonly("row",   &starling::retrieval::SemanticScored::row)
        .def_readonly("score", &starling::retrieval::SemanticScored::score);

    py::class_<starling::retrieval::SemanticResult>(m, "SemanticResult")
        .def_readonly("receipt", &starling::retrieval::SemanticResult::receipt)
        .def_readonly("rows",     &starling::retrieval::SemanticResult::rows)
        .def_readonly("degraded", &starling::retrieval::SemanticResult::degraded);

    py::class_<starling::retrieval::SemanticRetriever>(m, "SemanticRetriever")
        .def(py::init<starling::persistence::SqliteAdapter&,
                      starling::embedding::EmbeddingAdapter&,
                      starling::vector::VectorIndex&>(),
             py::keep_alive<1, 2>(), py::keep_alive<1, 3>(), py::keep_alive<1, 4>(),
             py::arg("adapter"), py::arg("embedder"), py::arg("index"))
        // vector_recall 先在 C++ 里同步嵌入查询词(真嵌入器是一次网络调用),所以和
        // embed、tick_one_batch 一样释放 GIL;参数与结果都是 C++ 值,lambda 里不碰 Python 对象。
        .def("vector_recall",
             [](starling::retrieval::SemanticRetriever& s,
                const starling::retrieval::SemanticRetrieverParams& p) {
                 return s.vector_recall(s.connection(), p);
             },
             py::arg("params"),
             py::call_guard<py::gil_scoped_release>());

    // ── P2.d: Pattern Completion ──────────────────────────────────────────
    py::class_<starling::retrieval::PatternCompletionParams>(
            m, "PatternCompletionParams")
        .def(py::init([](std::string tenant_id, std::string holder_id,
                         std::string holder_perspective, std::string cue_text,
                         int seed_k, int budget, int result_k, int node_cap,
                         double theta_propagate, double decay,
                         std::string trace_id, std::string query_id,
                         std::vector<std::string> audience_parties,
                         std::string as_of_iso8601,
                         bool enforce_reader_policy) {
            starling::retrieval::PatternCompletionParams p;
            p.tenant_id = std::move(tenant_id);
            p.holder_id = std::move(holder_id);
            p.holder_perspective = std::move(holder_perspective);
            p.cue_text = std::move(cue_text);
            p.seed_k = seed_k; p.budget = budget; p.result_k = result_k;
            p.node_cap = node_cap; p.theta_propagate = theta_propagate; p.decay = decay;
            p.trace_id = std::move(trace_id); p.query_id = std::move(query_id);
            p.audience_parties = std::move(audience_parties);
            p.as_of_iso8601 = std::move(as_of_iso8601);
            p.enforce_reader_policy = enforce_reader_policy;
            return p;
        }),
        py::arg("tenant_id") = "", py::arg("holder_id") = "",
        py::arg("holder_perspective") = "", py::arg("cue_text") = "",
        py::arg("seed_k") = 5, py::arg("budget") = 20, py::arg("result_k") = 20,
        py::arg("node_cap") = 1000, py::arg("theta_propagate") = 0.05,
        py::arg("decay") = 0.5, py::arg("trace_id") = "", py::arg("query_id") = "",
        py::arg("audience_parties") = std::vector<std::string>{},
        py::arg("as_of_iso8601") = "",
        py::arg("enforce_reader_policy") = false)
        .def_readwrite("audience_parties",      &starling::retrieval::PatternCompletionParams::audience_parties)
        .def_readwrite("as_of_iso8601",         &starling::retrieval::PatternCompletionParams::as_of_iso8601)
        .def_readwrite("enforce_reader_policy", &starling::retrieval::PatternCompletionParams::enforce_reader_policy)
        .def_readwrite("tenant_id",          &starling::retrieval::PatternCompletionParams::tenant_id)
        .def_readwrite("holder_id",          &starling::retrieval::PatternCompletionParams::holder_id)
        .def_readwrite("holder_perspective", &starling::retrieval::PatternCompletionParams::holder_perspective)
        .def_readwrite("cue_text",           &starling::retrieval::PatternCompletionParams::cue_text)
        .def_readwrite("seed_k",             &starling::retrieval::PatternCompletionParams::seed_k)
        .def_readwrite("budget",             &starling::retrieval::PatternCompletionParams::budget)
        .def_readwrite("result_k",           &starling::retrieval::PatternCompletionParams::result_k)
        .def_readwrite("node_cap",           &starling::retrieval::PatternCompletionParams::node_cap)
        .def_readwrite("theta_propagate",    &starling::retrieval::PatternCompletionParams::theta_propagate)
        .def_readwrite("decay",              &starling::retrieval::PatternCompletionParams::decay)
        .def_readwrite("trace_id",           &starling::retrieval::PatternCompletionParams::trace_id)
        .def_readwrite("query_id",           &starling::retrieval::PatternCompletionParams::query_id);

    py::class_<starling::retrieval::CompletionScored>(m, "CompletionScored")
        .def_readonly("row",        &starling::retrieval::CompletionScored::row)
        .def_readonly("activation", &starling::retrieval::CompletionScored::activation);

    py::class_<starling::retrieval::CompletionResult>(m, "CompletionResult")
        .def_readonly("receipt", &starling::retrieval::CompletionResult::receipt)
        .def_readonly("rows",                 &starling::retrieval::CompletionResult::rows)
        .def_readonly("completion_truncated", &starling::retrieval::CompletionResult::completion_truncated)
        .def_readonly("degraded",             &starling::retrieval::CompletionResult::degraded);

    py::class_<starling::retrieval::PatternCompletor>(m, "PatternCompletor")
        .def(py::init<starling::persistence::SqliteAdapter&,
                      starling::retrieval::SemanticRetriever&>(),
             py::keep_alive<1, 2>(), py::keep_alive<1, 3>(),
             py::arg("adapter"), py::arg("seeds"))
        .def("complete",
             [](starling::retrieval::PatternCompletor& s,
                const starling::retrieval::PatternCompletionParams& p) {
                 return s.complete(s.connection(), p);
             },
             py::arg("params"));
}

}  // namespace starling::bindings
