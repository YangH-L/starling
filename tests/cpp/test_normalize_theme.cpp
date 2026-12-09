#include "starling/schema/normalize_theme.hpp"
#include <gtest/gtest.h>
using starling::schema::normalize_theme;

TEST(NormalizeTheme, StripsArticleAndSingularizes) {
    EXPECT_EQ(normalize_theme("the cabbage"), "cabbage");
    EXPECT_EQ(normalize_theme("a backpack"), "backpack");
    EXPECT_EQ(normalize_theme("an apple"), "apple");
    EXPECT_EQ(normalize_theme("cabbages"), "cabbage");      // -s
    EXPECT_EQ(normalize_theme("the cabbages"), "cabbage");  // article + -s
    EXPECT_EQ(normalize_theme("boxes"), "box");             // -es after x
    EXPECT_EQ(normalize_theme("tomatoes"), "tomato");       // -es after o
    EXPECT_EQ(normalize_theme("crayons"), "crayon");
    EXPECT_EQ(normalize_theme("leaves"), "leaf");           // irregular
    EXPECT_EQ(normalize_theme("  Handbag  "), "handbag");   // trim + lowercase
}

TEST(NormalizeTheme, ConservativeFalsePositiveGuards) {
    EXPECT_EQ(normalize_theme("bus"), "bus");       // -us, not a plural
    EXPECT_EQ(normalize_theme("glass"), "glass");   // -ss
    EXPECT_EQ(normalize_theme("boss"), "boss");     // -ss
    EXPECT_EQ(normalize_theme("series"), "series"); // -is stoplist
    EXPECT_EQ(normalize_theme("ball"), "ball");     // no trailing s, unchanged
}

TEST(NormalizeTheme, StripsLeadingQuantifiersAndMerges) {
    EXPECT_EQ(normalize_theme("all three toys"), "three toy");
    EXPECT_EQ(normalize_theme("three toys"),     "three toy");
    EXPECT_EQ(normalize_theme("all three toy"),  "three toy");
    EXPECT_EQ(normalize_theme("both hands"),     "hand");
    EXPECT_EQ(normalize_theme("all the marbles"),"marble");
    EXPECT_EQ(normalize_theme("three toy"),      "three toy");   // idempotent
    EXPECT_EQ(normalize_theme("allowance"),      "allowance");   // "all" w/o space boundary untouched
}


TEST(NormalizeTheme, PreservesProperNamesAcronymsAndShortWords) {
    for (const auto& word : {"AWS", "Texas", "Paris", "Kubernetes", "status", "as", "is"}) {
        std::string expected(word);
        for (char& chr : expected) {
            if (chr >= 'A' && chr <= 'Z') {
                chr = static_cast<char>(chr + ('a' - 'A'));
            }
        }
        EXPECT_EQ(normalize_theme(word), expected) << word;
        EXPECT_EQ(normalize_theme(expected), expected) << "idempotence: " << word;
    }
    EXPECT_EQ(normalize_theme("the AWS"), "aws");
    EXPECT_EQ(normalize_theme("cabbages"), "cabbage");
    EXPECT_EQ(normalize_theme("boxes"), "box");
}


TEST(NormalizeTheme, OpaqueIdentifiersCanDisableInflection) { EXPECT_EQ(normalize_theme("HTTPS", false), "https"); EXPECT_EQ(normalize_theme("cabbages", false), "cabbages"); }


TEST(NormalizeTheme, PreservesMixedUtf8SuffixesAndUnicodeWhitespace) {
    EXPECT_EQ(normalize_theme("  中文AWS  "), "中文aws");
    EXPECT_EQ(normalize_theme("\xc2\xa0中文Status\xe3\x80\x80"), "中文status");
    EXPECT_EQ(normalize_theme("  😀Paris  "), "😀paris");
    EXPECT_EQ(normalize_theme(" 中文Boxes "), "中文boxes");
}



#include <array>
#include "starling/ascii.hpp"
TEST(AsciiUtf8, PrefixNeverSplitsCodepoints) {
    const std::string text = "A中😀Z";
    constexpr std::array<std::size_t, 10> expected = {0, 1, 1, 1, 4, 4, 4, 4, 8, 9};
    for (std::size_t idx = 0; idx < expected.size(); ++idx) {
        EXPECT_EQ(starling::ascii::utf8_prefix_size(text, idx), expected.at(idx));
    }
    for (int code = 128; code < 256; ++code) {
        const char byte = static_cast<char>(code);
        EXPECT_EQ(starling::ascii::lower(byte), byte);
        EXPECT_FALSE(starling::ascii::space(byte));
    }
}
