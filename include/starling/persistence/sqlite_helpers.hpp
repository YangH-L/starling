#pragma once
#include "starling/persistence/connection.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sqlite3.h>
#include <sstream>
#include <string>
#include <string_view>

namespace starling::persistence::detail {

// Throw a SqliteError tagged with the connection's last extended error code
// + a context-specific prefix. Use after a sqlite3_prepare_v2 returns non-OK
// or a sqlite3_step returns an unexpected code. 每个调用点都写成 `throw make_sqlite_error(...)`：
// 函数自己抛，所以 SQLITE_READONLY 抛出的是 ReadOnlyWriteRejected（裁定 R33），不会被 throw 表达式切成
// SqliteError；声明的返回类型只为让这种写法照常编译，永远不会真的返回。
[[noreturn]] inline starling::persistence::SqliteError make_sqlite_error(
    sqlite3* db, const char* what)
{
    starling::persistence::throw_sqlite_error(std::string(what) + ": " + sqlite3_errmsg(db),
                                              sqlite3_extended_errcode(db));
}

// Bind a std::string_view as TEXT with explicit length. SQLITE_TRANSIENT
// causes SQLite to copy the bytes during the call, so the view's storage
// only needs to outlive the bind itself. Using .data()+.size() avoids
// allocating a temporary std::string and is null-safe.
inline void bind_sv(sqlite3_stmt* s, int idx, std::string_view v) {
    sqlite3_bind_text(s, idx, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
}

// Reads a SQLite TEXT column with explicit sqlite3_column_bytes length so embedded
// NUL bytes are never silently truncated into C strings.
inline std::string column_text_exact(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
        return {};
    }
    const int nbytes = sqlite3_column_bytes(stmt, col);
    if (nbytes <= 0) {
        return {};
    }
    const auto* raw = sqlite3_column_text(stmt, col);
    if (raw == nullptr) {
        return {};
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return {reinterpret_cast<const char*>(raw), static_cast<std::size_t>(nbytes)};
}

inline bool has_embedded_nul(std::string_view text) noexcept {
    return text.find('\0') != std::string_view::npos;
}

inline bool has_disallowed_control_bytes(std::string_view text) noexcept {
    return std::ranges::any_of(text, [](const char chr) {
        const auto uch = static_cast<unsigned char>(chr);
        return uch < 0x20U || uch == 0x7FU;
    });
}

// ISO-8601 UTC string with second precision. Whole-second precision is
// intentional — outbox_sequence is the authoritative ordering key; created_at
// and inbox timestamps are for human inspection and TTL math, not ordering.
inline std::string iso8601_utc(std::chrono::system_clock::time_point t) {
    const std::time_t secs = std::chrono::system_clock::to_time_t(t);
    std::tm tm{};
    gmtime_r(&secs, &tm);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

inline bool table_exists(sqlite3* raw_db, std::string_view table_name) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1 LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    bind_sv(raw, 1, table_name);
    const bool exists = (sqlite3_step(raw) == SQLITE_ROW);
    sqlite3_finalize(raw);
    return exists;
}

inline bool column_exists(sqlite3* raw_db, std::string_view table_name,
                          std::string_view column_name) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db, "SELECT 1 FROM pragma_table_info(?1) WHERE name=?2 LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    bind_sv(raw, 1, table_name);
    bind_sv(raw, 2, column_name);
    const bool exists = (sqlite3_step(raw) == SQLITE_ROW);
    sqlite3_finalize(raw);
    return exists;
}

}  // namespace starling::persistence::detail
