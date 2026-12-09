#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "starling/retrieval/evidence_combination.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace starling::retrieval {
namespace {

using Json = nlohmann::ordered_json;

TEST(EvidenceCombinationTest, CandidatePoolAndPackingEnforceCutoffAdjacencyAndBudgets) {
    const Json history = Json::array({
        {{"session_id", "one"}, {"turn_id", "t0"}, {"turn_index", 0}, {"speaker", "Lin"},
         {"text", "I agree to no new tasks after six."}, {"observed_at", "2025-01-01T17:00:00Z"}},
        {{"session_id", "one"}, {"turn_id", "t1"}, {"turn_index", 1}, {"speaker", "Lin"},
         {"text", "Ning, revise figure three by tomorrow morning."}, {"observed_at", "2025-01-02T20:00:00Z"}},
        {{"session_id", "one"}, {"turn_id", "t2"}, {"turn_index", 2}, {"speaker", "Ning"},
         {"text", "I will revise it."}, {"observed_at", "2025-01-02T20:01:00Z"}},
        {{"session_id", "one"}, {"turn_id", "t3"}, {"turn_index", 3}, {"speaker", "Lin"},
         {"text", "A future statement."}, {"observed_at", "2026-01-01T00:00:00Z"}},
    });
    const Json baseline = {{"source_refs", Json::array({history[0], history[0]})}};
    const Json groups = Json::array({Json{{"source_refs", Json::array({history[1]})}}});

    const auto pool = Json::parse(evidence_candidate_pool(CandidatePoolRequest{
        baseline.dump(), groups.dump(), history.dump(), "2025-01-03T00:00:00Z", 48, "[]"}));
    ASSERT_EQ(pool.size(), 3U);
    EXPECT_EQ(pool[0]["evidence_id"], "E1");
    EXPECT_EQ(pool[1]["evidence_id"], "E2");
    EXPECT_EQ(pool[2]["evidence_id"], "E3");

    const Json selected_ids = Json::array({"E1", "E2", "E3", "E1"});
    const auto packed = Json::parse(
        pack_evidence(PackEvidenceRequest{pool.dump(), selected_ids.dump(), 10, 12000}));
    EXPECT_EQ(packed["refs"].size(), 3U);

    const auto tiny = Json::parse(
        pack_evidence(PackEvidenceRequest{pool.dump(), selected_ids.dump(), 10, 1}));
    EXPECT_TRUE(tiny["refs"].empty());

    EXPECT_THROW(
        pack_evidence(PackEvidenceRequest{pool.dump(), R"(["unknown"])", 10, 12000}),
        std::invalid_argument);
}

TEST(EvidenceCombinationTest, SocialEvidenceValidatesQuotesHoldersAndReplyLinks) {
    const Json candidates = Json::array({
        {{"evidence_id", "E1"}, {"session_id", "one"}, {"turn_id", "t0"}, {"turn_index", 0},
         {"speaker", "Lin"}, {"text", "I agree to no new tasks after six."},
         {"observed_at", "2025-01-01T17:00:00Z"}},
        {{"evidence_id", "E2"}, {"session_id", "one"}, {"turn_id", "t1"}, {"turn_index", 1},
         {"speaker", "Lin"}, {"text", "Ning, revise figure three by tomorrow morning."},
         {"observed_at", "2025-01-02T20:00:00Z"}},
        {{"evidence_id", "E3"}, {"session_id", "one"}, {"turn_id", "t2"}, {"turn_index", 2},
         {"speaker", "Ning"}, {"text", "I will revise it."},
         {"observed_at", "2025-01-02T20:01:00Z"}},
    });
    const Json selection = {
        {"selected_ids", Json::array({"E1", "E2", "E3"})},
        {"frames", Json::array({
            {{"evidence_id", "E1"}, {"holder", "Lin"}, {"kind", "public_position"},
             {"quote", "I agree to no new tasks after six."}},
            {{"evidence_id", "E2"}, {"holder", "Ning"}, {"kind", "commitment"},
             {"quote", "Ning, revise figure three by tomorrow morning."}},
            {{"evidence_id", "E3"}, {"holder", "Ning"}, {"kind", "acknowledgement"},
             {"quote", "I will revise it."}, {"about_evidence_id", "E2"}},
            {{"evidence_id", "E1"}, {"holder", "Hidden"}, {"kind", "public_position"},
             {"quote", "I agree to no new tasks after six."}},
            {{"evidence_id", "E1"}, {"holder", "Lin"}, {"kind", "public_position"},
             {"quote", "fabricated quote"}},
        })},
    };
    const auto packed = Json::parse(pack_social_evidence(
        PackSocialEvidenceRequest{candidates.dump(), selection.dump(), 10, 12000}));
    ASSERT_EQ(packed["frames"].size(), 3U);
    EXPECT_EQ(packed["frames"][0]["attribution"], "speaker");
    EXPECT_EQ(packed["frames"][1]["attribution"], "mentioned");
    EXPECT_EQ(packed["frames"][2]["attribution"], "speaker");
    EXPECT_EQ(packed["frames"][2]["about_evidence_id"], "E2");

    const auto holders =
        social_option_holders(R"(["Lin and Ning", "Ning"])", {"Lin", "Ning", "Hidden"});
    ASSERT_EQ(holders.size(), 2U);
    EXPECT_EQ(holders[0], "Ning");
    EXPECT_EQ(holders[1], "Lin");
}

TEST(EvidenceCombinationTest, CoverageSynthesisAndQueryMergingRespectBudgets) {
    EXPECT_TRUE(evidence_needs_synthesis("How much money did I raise in total?"));
    EXPECT_TRUE(evidence_needs_synthesis("总共去了几次？"));
    EXPECT_FALSE(evidence_needs_synthesis("Where do I live?"));
    EXPECT_NE(evidence_coverage_query("How much money did I raise in total?").find("fundraising"),
              std::string::npos);
    EXPECT_EQ(evidence_coverage_query("Where do I live?"), "Where do I live?");

    const auto make_ref = [](const std::string& sess, int idx, const std::string& speaker) {
        return Json{
            {"engram_ref", sess}, {"clause_id", std::to_string(idx)},
            {"session_id", sess}, {"turn_id", sess + ":" + std::to_string(idx)},
            {"observed_at", "2025-01-01T00:00:00Z"}, {"turn_index", idx}, {"speaker", speaker},
        };
    };
    const Json baseline = {
        {"block",
         "[SOURCE] {} text=\"I raised 10 dollars.\"\n"
         "[SOURCE] {} text=\"I raised 10 dollars.\"\n"
         "[SOURCE] {} text=\"I raised 10 dollars.\"\n"
         "[SOURCE] {} text=\"How to organize events\"\n"
         "[FACT] an existing statement"},
        {"source_refs", Json::array({
            make_ref("a", 0, "user"), make_ref("a", 1, "user"),
            make_ref("a", 2, "user"), make_ref("a", 3, "assistant"),
        })},
    };
    const Json candidates = {
        {"block",
         "[SOURCE] {} text=\"I raised 10 dollars.\"\n"
         "[SOURCE] {} text=\"A 100 dollar budget is useful.\"\n"
         "[SOURCE] {} text=\"I raised 20 dollars.\""},
        {"source_refs", Json::array({
            make_ref("a", 0, "user"), make_ref("b", 0, "assistant"), make_ref("c", 0, "user"),
        })},
    };

    const auto selected = Json::parse(select_evidence_context(SelectContextRequest{
        "How much money did I raise in total?", baseline.dump(), candidates.dump(), 5, 256}));
    std::vector<std::string> sessions;
    for (const auto& ref : selected["refs"]) {
        sessions.push_back(ref["session_id"].get<std::string>());
    }
    EXPECT_NE(std::find(sessions.begin(), sessions.end(), "c"), sessions.end());
    EXPECT_EQ(std::find(sessions.begin(), sessions.end(), "b"), sessions.end());
    EXPECT_LE(selected["block"].get<std::string>().size(), 256U);
}

}  // namespace
}  // namespace starling::retrieval
