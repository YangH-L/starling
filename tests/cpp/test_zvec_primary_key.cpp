#include <gtest/gtest.h>

#include <regex>
#include <string>

#include "starling/vector/zvec_primary_key.hpp"

namespace starling::vector::detail {

namespace {

bool matches_native_zvec_doc_pk_regex(const std::string& pk) {
    static const std::regex kNativeRegex("^[a-zA-Z0-9_!@#$%+=.-]{1,64}$");
    return std::regex_match(pk, kNativeRegex);
}

}  // namespace

TEST(ZvecPrimaryKey, EncodedKeysAlwaysSatisfyNativeZvecDocPkRegex) {
    const std::string long_tenant(100, 't');
    const std::string long_stmt(100, 's');

    const auto compact = encode_zvec_primary_key("default", "s1");
    EXPECT_EQ(compact, "sv2_7_2_defaults1");
    EXPECT_TRUE(is_valid_zvec_pk(compact));
    EXPECT_TRUE(matches_native_zvec_doc_pk_regex(compact));
    ASSERT_TRUE(decode_zvec_statement_id(compact, "default").has_value());
    EXPECT_EQ(*decode_zvec_statement_id(compact, "default"), "s1");

    const auto with_sep = encode_zvec_primary_key("tenant:a", "2:ab/statement:1");
    EXPECT_TRUE(with_sep.starts_with(kZvecPkHashPrefix));
    EXPECT_EQ(with_sep.size(), 64u);
    EXPECT_TRUE(is_valid_zvec_pk(with_sep));
    EXPECT_TRUE(matches_native_zvec_doc_pk_regex(with_sep));
    EXPECT_FALSE(decode_zvec_statement_id(with_sep, "tenant:a").has_value());
    ASSERT_TRUE(decode_zvec_statement_id(with_sep, "tenant:a", "2:ab/statement:1").has_value());
    EXPECT_EQ(*decode_zvec_statement_id(with_sep, "tenant:a", "2:ab/statement:1"),
              "2:ab/statement:1");
    EXPECT_FALSE(decode_zvec_statement_id(with_sep, "tenant:b", "2:ab/statement:1").has_value());
    EXPECT_FALSE(decode_zvec_statement_id(with_sep, "tenant:a", "wrong-stmt").has_value());

    const auto overlong = encode_zvec_primary_key(long_tenant, long_stmt);
    EXPECT_TRUE(overlong.starts_with(kZvecPkHashPrefix));
    EXPECT_EQ(overlong.size(), 64u);
    EXPECT_TRUE(is_valid_zvec_pk(overlong));
    EXPECT_TRUE(matches_native_zvec_doc_pk_regex(overlong));
    ASSERT_TRUE(decode_zvec_statement_id(overlong, long_tenant, long_stmt).has_value());
    EXPECT_EQ(*decode_zvec_statement_id(overlong, long_tenant, long_stmt), long_stmt);
    EXPECT_FALSE(decode_zvec_statement_id(overlong, "other", long_stmt).has_value());
}

TEST(ZvecPrimaryKey, SharedStatementIdsProduceTenantScopedKeys) {
    const auto a = encode_zvec_primary_key("tenant-a", "shared");
    const auto b = encode_zvec_primary_key("tenant-b", "shared");
    EXPECT_NE(a, b);
    EXPECT_TRUE(matches_native_zvec_doc_pk_regex(a));
    EXPECT_TRUE(matches_native_zvec_doc_pk_regex(b));
    EXPECT_EQ(*decode_zvec_statement_id(a, "tenant-a"), "shared");
    EXPECT_EQ(*decode_zvec_statement_id(b, "tenant-b"), "shared");
    EXPECT_FALSE(decode_zvec_statement_id(a, "tenant-b").has_value());
}

TEST(ZvecPrimaryKey, LegacyV1AndBareIdsDecodeCleanly) {
    const std::string legacy_v1 = "starling:v1:8:16:tenant:a2:ab/statement:1";
    ASSERT_TRUE(decode_zvec_statement_id(legacy_v1, "tenant:a").has_value());
    EXPECT_EQ(*decode_zvec_statement_id(legacy_v1, "tenant:a"), "2:ab/statement:1");
    EXPECT_FALSE(decode_zvec_statement_id(legacy_v1, "tenant:b").has_value());

    EXPECT_EQ(*decode_zvec_statement_id("plain-id", "tenant"), "plain-id");
    EXPECT_EQ(*decode_zvec_statement_id("2:ablooks-prefixed", "ab"),
              "2:ablooks-prefixed");
}

TEST(ZvecPrimaryKey, MalformedVersionedKeysFailClosedAndLiteralBarePrefixesSurvive) {
    // Colon-prefixed starling:v1: cannot be a native zvec bare PK, so malformed keys fail closed.
    EXPECT_FALSE(decode_zvec_statement_id("starling:v1:x:1:ab", "a").has_value());
    EXPECT_FALSE(decode_zvec_statement_id("starling:v1:1:x:ab", "a").has_value());
    EXPECT_FALSE(decode_zvec_statement_id("starling:v1:2:1:ab", "ab").has_value());
    EXPECT_FALSE(decode_zvec_statement_id("starling:v1:1:2:ab", "a").has_value());
    EXPECT_FALSE(decode_zvec_statement_id("starling:v1:1:1:a", "a").has_value());

    // Structurally valid sv2_/sh2_ keys still enforce strict tenant / hash verification.
    EXPECT_TRUE(is_encoded_zvec_pk("sv2_7_2_defaults1"));
    EXPECT_FALSE(decode_zvec_statement_id("sv2_7_2_defaults1", "other").has_value());
    const std::string fake_hash = "sh2_" + std::string(60, '0');
    EXPECT_TRUE(is_encoded_zvec_pk(fake_hash));
    EXPECT_FALSE(decode_zvec_statement_id(fake_hash, "a", "s").has_value());
    EXPECT_FALSE(decode_zvec_statement_id(fake_hash, "a").has_value());

    // Pre-existing bare legacy IDs that happen to start with sv2_ or sh2_ must remain
    // retrievable as literal bare IDs rather than disappearing behind prefix matching.
    EXPECT_FALSE(is_encoded_zvec_pk("sv2_legacy"));
    EXPECT_FALSE(is_encoded_zvec_pk("sh2_legacy"));
    EXPECT_EQ(*decode_zvec_statement_id("sv2_legacy", "default"), "sv2_legacy");
    EXPECT_EQ(*decode_zvec_statement_id("sh2_legacy", "default"), "sh2_legacy");
    EXPECT_EQ(*decode_zvec_statement_id("sv2_x_1_ab", "a"), "sv2_x_1_ab");
    EXPECT_EQ(*decode_zvec_statement_id("sh2_invalid", "a", "s"), "sh2_invalid");
}

}  // namespace starling::vector::detail
