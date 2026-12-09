#pragma once

#include "starling/crypto/sha256.hpp"

#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace starling::vector::detail {

inline constexpr std::string_view kZvecPkPrefix = "starling:v1:";
inline constexpr std::string_view kZvecPkV2Prefix = "sv2_";
inline constexpr std::string_view kZvecPkHashPrefix = "sh2_";
inline constexpr std::size_t kZvecPkMaxLen = 64U;

inline bool is_valid_zvec_pk_char(char c) {
    return (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') ||
           c == '_' || c == '!' || c == '@' || c == '#' ||
           c == '$' || c == '%' || c == '+' || c == '=' ||
           c == '.' || c == '-';
}

// Matches pinned zvec v0.5.0 DOC_PK_REGEX("^[a-zA-Z0-9_!@#$%+=.-]{1,64}$").
inline bool is_valid_zvec_pk(std::string_view s) {
    if (s.empty() || s.size() > kZvecPkMaxLen) {
        return false;
    }
    for (const char c : s) {
        if (!is_valid_zvec_pk_char(c)) {
            return false;
        }
    }
    return true;
}

inline std::string encode_zvec_primary_key(std::string_view tenant_id,
                                           std::string_view stmt_id) {
    std::string candidate;
    candidate.reserve(kZvecPkV2Prefix.size() + 24U + tenant_id.size() + stmt_id.size());
    candidate.append(kZvecPkV2Prefix);
    candidate.append(std::to_string(tenant_id.size()));
    candidate.push_back('_');
    candidate.append(std::to_string(stmt_id.size()));
    candidate.push_back('_');
    candidate.append(tenant_id);
    candidate.append(stmt_id);
    if (is_valid_zvec_pk(candidate)) {
        return candidate;
    }

    std::string material;
    material.reserve(24U + tenant_id.size() + stmt_id.size());
    material.append(std::to_string(tenant_id.size()));
    material.push_back(':');
    material.append(tenant_id);
    material.push_back(':');
    material.append(stmt_id);
    constexpr std::size_t kHashSuffixLen = kZvecPkMaxLen - kZvecPkHashPrefix.size();
    return std::string(kZvecPkHashPrefix) +
           starling::crypto::sha256_hex(material).substr(0, kHashSuffixLen);
}

inline bool is_lower_hex_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

inline std::optional<std::size_t> parse_zvec_pk_size(std::string_view text) {
    if (text.empty()) return std::nullopt;
    std::size_t value = 0;
    const auto [ptr, ec] = std::from_chars(
        text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size())
        return std::nullopt;
    return value;
}

inline bool is_strict_delimited_zvec_pk(std::string_view pk,
                                        std::string_view prefix,
                                        char delim) {
    if (!pk.starts_with(prefix)) return false;
    const auto tenant_len_begin = prefix.size();
    const auto tenant_len_end = pk.find(delim, tenant_len_begin);
    if (tenant_len_end == std::string_view::npos) return false;
    const auto stmt_len_end = pk.find(delim, tenant_len_end + 1U);
    if (stmt_len_end == std::string_view::npos) return false;
    const auto tenant_size = parse_zvec_pk_size(
        pk.substr(tenant_len_begin, tenant_len_end - tenant_len_begin));
    const auto stmt_size = parse_zvec_pk_size(
        pk.substr(tenant_len_end + 1U, stmt_len_end - tenant_len_end - 1U));
    if (!tenant_size || !stmt_size) return false;
    const auto tenant_begin = stmt_len_end + 1U;
    const auto remaining = pk.size() - tenant_begin;
    return *tenant_size <= remaining && *stmt_size == remaining - *tenant_size;
}

inline bool is_strict_hashed_zvec_pk(std::string_view pk) {
    if (!pk.starts_with(kZvecPkHashPrefix) || pk.size() != kZvecPkMaxLen) {
        return false;
    }
    for (std::size_t i = kZvecPkHashPrefix.size(); i < pk.size(); ++i) {
        if (!is_lower_hex_char(pk[i])) return false;
    }
    return true;
}

// True iff `pk` has the exact structural form of a Starling-encoded scoped key
// (sv2_, sh2_, or legacy starling:v1:). Literal bare IDs such as "sv2_legacy"
// or "sh2_legacy" return false.
inline bool is_encoded_zvec_pk(std::string_view pk) {
    return is_strict_delimited_zvec_pk(pk, kZvecPkV2Prefix, '_') ||
           is_strict_hashed_zvec_pk(pk) ||
           is_strict_delimited_zvec_pk(pk, kZvecPkPrefix, ':');
}

inline std::optional<std::string> decode_zvec_statement_id(
        std::string_view pk,
        std::string_view expected_tenant,
        std::string_view stored_stmt_id = "") {
    const auto decode_delimited =
        [&](std::string_view prefix, char delim) -> std::optional<std::string> {
        const auto tenant_len_begin = prefix.size();
        const auto tenant_len_end = pk.find(delim, tenant_len_begin);
        if (tenant_len_end == std::string_view::npos) return std::nullopt;
        const auto stmt_len_end = pk.find(delim, tenant_len_end + 1U);
        if (stmt_len_end == std::string_view::npos) return std::nullopt;
        const auto tenant_size = parse_zvec_pk_size(
            pk.substr(tenant_len_begin, tenant_len_end - tenant_len_begin));
        const auto stmt_size = parse_zvec_pk_size(
            pk.substr(tenant_len_end + 1U, stmt_len_end - tenant_len_end - 1U));
        if (!tenant_size || !stmt_size) return std::nullopt;

        const auto tenant_begin = stmt_len_end + 1U;
        const auto remaining = pk.size() - tenant_begin;
        if (*tenant_size > remaining || *stmt_size != remaining - *tenant_size)
            return std::nullopt;
        if (pk.substr(tenant_begin, *tenant_size) != expected_tenant)
            return std::nullopt;
        return std::string(pk.substr(tenant_begin + *tenant_size, *stmt_size));
    };

    if (is_strict_delimited_zvec_pk(pk, kZvecPkV2Prefix, '_')) {
        return decode_delimited(kZvecPkV2Prefix, '_');
    }
    if (is_strict_hashed_zvec_pk(pk)) {
        if (stored_stmt_id.empty()) {
            return std::nullopt;
        }
        if (encode_zvec_primary_key(expected_tenant, stored_stmt_id) == pk) {
            return std::string(stored_stmt_id);
        }
        return std::nullopt;
    }
    if (pk.starts_with(kZvecPkPrefix)) {
        return decode_delimited(kZvecPkPrefix, ':');
    }
    return std::string(pk);
}

}  // namespace starling::vector::detail
