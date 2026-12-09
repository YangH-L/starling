// bind_02_persistence — M0.2: BusEvent / compute_idempotency_key / SqliteAdapter
// Split verbatim from bindings/python/module.cpp (original lines 300-365).
// Registration order across bind_01..bind_12 mirrors the original file and is
// load-bearing (pybind11 requires base classes registered before derived).

#include "bind_common.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "starling/bus/bus_event.hpp"
#include "starling/bus/outbox_writer.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/stmt.hpp"

namespace starling::bindings {

namespace {

struct SqlBlob {
    std::string data;
};

using SqlValue = std::variant<std::monostate, std::int64_t, double, std::string, SqlBlob>;

SqlValue py_to_sql_value(const py::handle& obj) {
    if (obj.is_none()) {
        return std::monostate{};
    }
    if (py::isinstance<py::bool_>(obj)) {
        return static_cast<std::int64_t>(py::cast<bool>(obj) ? 1 : 0);
    }
    if (py::isinstance<py::int_>(obj)) {
        return py::cast<std::int64_t>(obj);
    }
    if (py::isinstance<py::float_>(obj)) {
        return py::cast<double>(obj);
    }
    if (py::isinstance<py::str>(obj)) {
        return py::cast<std::string>(obj);
    }
    if (py::isinstance<py::bytes>(obj)) {
        return SqlBlob{py::cast<std::string>(py::reinterpret_borrow<py::bytes>(obj))};
    }
    if (py::isinstance<py::bytearray>(obj)) {
        const auto raw_obj = py::reinterpret_borrow<py::object>(obj);
        return SqlBlob{py::cast<std::string>(py::bytes(raw_obj))};
    }
    throw py::type_error("unsupported SQLite parameter type");
}

py::object sql_value_to_py(const SqlValue& val) {
    if (std::holds_alternative<std::monostate>(val)) {
        return py::none();
    }
    if (const auto* int_val = std::get_if<std::int64_t>(&val)) {
        return py::int_(*int_val);
    }
    if (const auto* dbl_val = std::get_if<double>(&val)) {
        return py::float_(*dbl_val);
    }
    if (const auto* str_val = std::get_if<std::string>(&val)) {
        return py::str(*str_val);
    }
    const auto& blob = std::get<SqlBlob>(val);
    return py::bytes(blob.data);
}

void bind_sql_value(sqlite3* raw_db, sqlite3_stmt* stmt, int idx, const SqlValue& val) {
    int code = SQLITE_OK;
    if (std::holds_alternative<std::monostate>(val)) {
        code = sqlite3_bind_null(stmt, idx);
    } else if (const auto* int_val = std::get_if<std::int64_t>(&val)) {
        code = sqlite3_bind_int64(stmt, idx, *int_val);
    } else if (const auto* dbl_val = std::get_if<double>(&val)) {
        code = sqlite3_bind_double(stmt, idx, *dbl_val);
    } else if (const auto* str_val = std::get_if<std::string>(&val)) {
        code = sqlite3_bind_text(stmt, idx, str_val->data(), static_cast<int>(str_val->size()),
                                 SQLITE_TRANSIENT);
    } else {
        const auto& blob = std::get<SqlBlob>(val);
        const void* ptr = blob.data.empty() ? static_cast<const void*>("")
                                            : static_cast<const void*>(blob.data.data());
        code = sqlite3_bind_blob64(stmt, idx, ptr, static_cast<sqlite3_uint64>(blob.data.size()),
                                   SQLITE_TRANSIENT);
    }
    if (code != SQLITE_OK) {
        throw starling::persistence::detail::make_sqlite_error(raw_db,
                                                               "ReadOnlyConnection: bind failed");
    }
}

SqlValue read_sql_column(sqlite3_stmt* stmt, int col) {
    switch (sqlite3_column_type(stmt, col)) {
        case SQLITE_NULL:
            return std::monostate{};
        case SQLITE_INTEGER:
            return static_cast<std::int64_t>(sqlite3_column_int64(stmt, col));
        case SQLITE_FLOAT:
            return sqlite3_column_double(stmt, col);
        case SQLITE_TEXT:
            return starling::persistence::detail::column_text_exact(stmt, col);
        case SQLITE_BLOB: {
            const int nbytes = sqlite3_column_bytes(stmt, col);
            if (nbytes <= 0) {
                return SqlBlob{{}};
            }
            const void* raw = sqlite3_column_blob(stmt, col);
            if (raw == nullptr) {
                return SqlBlob{{}};
            }
            std::string out(static_cast<std::size_t>(nbytes), '\0');
            std::memcpy(out.data(), raw, static_cast<std::size_t>(nbytes));
            return SqlBlob{std::move(out)};
        }
        default:
            return std::monostate{};
    }
}

// Read-only SQLite connection executing through Starling's own linked libsqlite3
// so Python callers (dashboard inspection, embed-depth sampling) never load a
// second libsqlite3 copy against C++-owned WAL databases in the same process.
class ReadOnlyConnection {
public:
    static std::unique_ptr<ReadOnlyConnection> open(const std::string& path, bool frozen) {
        auto conn = starling::persistence::Connection::open_read_only(
            path, frozen ? starling::persistence::ReadOnlyFreeze::Frozen
                         : starling::persistence::ReadOnlyFreeze::Shared);
        conn.exec("PRAGMA query_only = ON");
        return std::unique_ptr<ReadOnlyConnection>(new ReadOnlyConnection(std::move(conn)));
    }

    [[nodiscard]] bool immutable() const noexcept { return conn_.immutable(); }
    void close() noexcept { conn_.close(); }

    py::tuple query(const std::string& sql, const py::sequence& params) {
        std::vector<SqlValue> bound;
        bound.reserve(py::len(params));
        for (const auto& item : params) {
            bound.push_back(py_to_sql_value(item));
        }

        std::vector<std::string> col_names;
        std::vector<std::vector<SqlValue>> rows;
        {
            const py::gil_scoped_release release;
            if (!conn_.is_open()) {
                throw starling::persistence::SqliteError("read-only connection is closed",
                                                         SQLITE_MISUSE);
            }
            starling::persistence::Stmt stmt(conn_.raw(), sql.c_str());
            int bind_idx = 0;
            for (const auto& param : bound) {
                ++bind_idx;
                bind_sql_value(conn_.raw(), stmt.raw(), bind_idx, param);
            }
            const int ncols = sqlite3_column_count(stmt.raw());
            col_names.reserve(static_cast<std::size_t>(ncols));
            for (int col = 0; col < ncols; ++col) {
                const char* cname = sqlite3_column_name(stmt.raw(), col);
                col_names.emplace_back(cname != nullptr ? cname : "");
            }
            while (stmt.step_row()) {
                std::vector<SqlValue> row;
                row.reserve(static_cast<std::size_t>(ncols));
                for (int col = 0; col < ncols; ++col) {
                    row.push_back(read_sql_column(stmt.raw(), col));
                }
                rows.push_back(std::move(row));
            }
        }

        py::list py_cols_list;
        for (const auto& name : col_names) {
            py_cols_list.append(py::str(name));
        }
        py::list py_rows;
        for (const auto& row : rows) {
            py::list py_row_list;
            for (const auto& cell : row) {
                py_row_list.append(sql_value_to_py(cell));
            }
            py_rows.append(py::tuple(py_row_list));
        }
        return py::make_tuple(py::tuple(py_cols_list), std::move(py_rows));
    }

private:
    explicit ReadOnlyConnection(starling::persistence::Connection conn)
        : conn_(std::move(conn)) {}

    starling::persistence::Connection conn_;
};

}  // namespace

void bind_02_persistence(pybind11::module_& m) {
    using namespace pybind11::literals;

    // ----- M0.2: bus + persistence bindings -----

    py::class_<starling::bus::BusEvent>(m, "BusEvent")
        .def(py::init<>())
        .def_readwrite("event_id",        &starling::bus::BusEvent::event_id)
        .def_readwrite("tenant_id",       &starling::bus::BusEvent::tenant_id)
        .def_readwrite("event_type",      &starling::bus::BusEvent::event_type)
        .def_readwrite("primary_id",      &starling::bus::BusEvent::primary_id)
        .def_readwrite("aggregate_id",    &starling::bus::BusEvent::aggregate_id)
        .def_readwrite("outbox_sequence", &starling::bus::BusEvent::outbox_sequence)
        .def_readwrite("causation_chain", &starling::bus::BusEvent::causation_chain)
        .def_readwrite("idempotency_key", &starling::bus::BusEvent::idempotency_key)
        .def_readwrite("payload_json",    &starling::bus::BusEvent::payload_json)
        .def_readwrite("created_at",      &starling::bus::BusEvent::created_at)
        .def_readwrite("version",         &starling::bus::BusEvent::version);

    m.def("compute_idempotency_key",
          [](std::string event_type, std::string aggregate_id,
             std::string canonical_key, std::string causation_root,
             std::string window_bucket) {
              // Take by value so we own stable storage; pass string_views into
              // the C++ formula. Avoids any lifetime question on the Python
              // str → string_view conversion path.
              return starling::bus::compute_idempotency_key(
                  event_type, aggregate_id, canonical_key,
                  causation_root, window_bucket);
          },
          py::arg("event_type"),
          py::arg("aggregate_id"),
          py::arg("canonical_key"),
          py::arg("causation_root"),
          py::arg("window_bucket"));

    // SqliteAdapter is non-copyable + non-movable (Adapter base deletes both).
    // The unique_ptr holder lets pybind take ownership from open()'s factory.
    py::class_<starling::persistence::SqliteAdapter,
               std::unique_ptr<starling::persistence::SqliteAdapter>>(m, "SqliteAdapter")
        .def_static("open", [](const std::string& path) {
            return starling::persistence::SqliteAdapter::open(path);
        }, py::arg("db_path"))
        .def_static("open_read_only", [](const std::string& path, bool frozen) {
            return starling::persistence::SqliteAdapter::open_read_only(
                path, frozen ? starling::persistence::ReadOnlyFreeze::Frozen
                             : starling::persistence::ReadOnlyFreeze::Shared);
        }, py::arg("db_path"), py::arg("frozen") = false, py::call_guard<py::gil_scoped_release>(),
           "Open an existing database read-only (mode=ro): no migrations, no "
           "journal_mode change, no directories. write_admitted() is always False. "
           "frozen=True allows immutable=1 for a WAL-header file with no -wal/-shm (R36); "
           "pass it only when no writer can open the file while this adapter lives.")
        .def_property_readonly("read_only",
             &starling::persistence::SqliteAdapter::read_only)
        .def_property_readonly("immutable",
             &starling::persistence::SqliteAdapter::immutable,
             "True when the read-only connection was opened with immutable=1 "
             "(frozen=True on a WAL-mode library with no -wal/-shm): it does not see later writes.")
        .def("schema_version",
             &starling::persistence::SqliteAdapter::schema_version,
             py::call_guard<py::gil_scoped_release>(),
             "MAX(version) of schema_migrations; 0 when the table does not exist.")
        .def_property_readonly("schema_behind",
             &starling::persistence::SqliteAdapter::schema_behind,
             "schema_version() < latest_schema_version(), decided in C++ (R31 M5).")
        .def("declare_capability",
             &starling::persistence::SqliteAdapter::declare_capability)
        .def("has_index",
             [](starling::persistence::SqliteAdapter& adapter, std::string_view name) {
                 return adapter.has_index(name);
             },
             py::arg("name"),
             "Returns whether a named SQLite index exists (legacy-compat probe: "
             "proves existence only, NOT tenant-isolation semantics).")
        .def("check_final_query",
             &starling::persistence::SqliteAdapter::check_final_query,
             py::arg("sql"))
        .def_property_readonly("db_path", [](const starling::persistence::SqliteAdapter& a) {
            return a.db_path().string();
        })
        // append_event_unsafe is a TEST-ONLY shortcut: it wraps OutboxWriter in
        // a self-contained transaction, bypassing the producer's domain write.
        // Real producers must share their own transaction with OutboxWriter —
        // this binding exists solely so TC-NEW-OUTBOX-IDEMP can seed events
        // without duplicating the schema layer in Python. The CI static scan
        // refuses any prod-entrypoint reference to this name.
        // NOLINT(starling-testing-isolation): definition site of the test-only
        // binding; prod call sites are still rejected by the scanner.
        .def("append_event_unsafe", [](starling::persistence::SqliteAdapter& a,
                                        starling::bus::BusEvent& ev) {
            starling::persistence::TransactionGuard g(a.connection());
            starling::bus::OutboxWriter w(a.connection());
            w.append(ev);
            g.commit();
        }, py::arg("event"))
        .def("close", &starling::persistence::SqliteAdapter::close,
             py::call_guard<py::gil_scoped_release>(),
             "Merge the WAL into the main file and release the sqlite handle. "
             "Idempotent. connection() raises RuntimeError afterwards. The caller "
             "must have no call in flight (starling.Memory.close ensures this).")
        .def("write_admitted",
             &starling::persistence::SqliteAdapter::write_admitted,
             "Returns True when the adapter's write gate allows writes "
             "(no hook set → always True; DRAINING → False).")
        .def("clear_statement_vectors",
             [](starling::persistence::SqliteAdapter& adapter, std::string_view tenant_id) {
                 return adapter.clear_statement_vectors(tenant_id);
             },
             py::arg("tenant_id"),
             py::call_guard<py::gil_scoped_release>(),
             "Delete all stored statement vectors for tenant_id on this adapter's connection, "
             "honoring read-only and write-gate guards.")
        .def("connection",
             &starling::persistence::SqliteAdapter::connection,
             py::return_value_policy::reference_internal);

    py::class_<ReadOnlyConnection, std::unique_ptr<ReadOnlyConnection>>(m, "ReadOnlyConnection")
        .def_static("open", &ReadOnlyConnection::open,
                    py::arg("db_path"), py::arg("frozen") = false,
                    py::call_guard<py::gil_scoped_release>(),
                    "Open db_path read-only through Starling's linked libsqlite3 with "
                    "PRAGMA query_only = ON (avoids dual-libsqlite3 WAL -shm hazards).")
        .def_property_readonly("immutable", &ReadOnlyConnection::immutable)
        .def("query", &ReadOnlyConnection::query,
             py::arg("sql"), py::arg("params") = py::tuple())
        .def("close", &ReadOnlyConnection::close,
             py::call_guard<py::gil_scoped_release>());

    // 裁定 R36：只读打开的 URI（Connection::read_only_uri）。看板的检视连接（queries.open_ro）用
    // sqlite3.connect(uri, uri=True) 打开它，与 C++ 的只读打开同一个 URI。frozen 默认 False（Shared，普通 mode=ro）；
    // 已登记世界传 world_read_only_frozen(record)，Python 不自己判。
    m.def("read_only_uri",
          [](const std::string& path, bool frozen) {
              return starling::persistence::Connection::read_only_uri(
                         path, frozen ? starling::persistence::ReadOnlyFreeze::Frozen
                                      : starling::persistence::ReadOnlyFreeze::Shared)
                  .uri;
          },
          py::arg("path"), py::arg("frozen") = false,
          "The URI C++ passes to sqlite3_open_v2 for a read-only open of path: "
          "file:<resolved path>?mode=ro. With frozen=True, &immutable=1 is added for a "
          "WAL-header file with no -wal/-shm beside it (R36).");

    // SQLite 错误家族：ReadOnlyWriteRejected 继承 SqliteError（两者皆为 RuntimeError 子类）。
    auto sqlite_err = py::register_exception<starling::persistence::SqliteError>(
        m, "SqliteError", PyExc_RuntimeError);
    py::register_exception<starling::persistence::ReadOnlyWriteRejected>(
        m, "ReadOnlyWriteRejected", sqlite_err.ptr());

    m.def("latest_schema_version",
          &starling::persistence::MigrationRunner::latest_embedded_version,
          "Highest migration version embedded in this build.");
}

}  // namespace starling::bindings
