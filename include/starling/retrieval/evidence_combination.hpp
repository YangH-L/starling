#pragma once

#include <string>
#include <vector>

namespace starling::retrieval {

struct CandidatePoolRequest {
    std::string baseline_json;
    std::string groups_json;
    std::string history_json;
    std::string as_of;
    int limit = 48;
    std::string speaker_groups_json = "[]";
};

struct SelectionPromptRequest {
    std::string question;
    std::string options_json;
    std::string candidates_json;
};

struct PackEvidenceRequest {
    std::string candidates_json;
    std::string selected_ids_json;
    int max_items = 10;
    int max_bytes = 12000;
};

struct CombinationPromptRequest {
    std::string question;
    std::string options_json;
    std::string block;
    std::string as_of;
    std::string instruction;
};

struct CandidatePriorityRequest {
    std::string question;
    std::string ref_json;
    std::string line;
};

struct SelectContextRequest {
    std::string question;
    std::string baseline_json;
    std::string candidates_json;
    int max_items = 10;
    int max_bytes = 12000;
};

struct MergeEvidenceRequest {
    std::string baseline_json;
    std::string groups_json;
    int max_items = 10;
    int max_bytes = 12000;
};

struct PackSocialEvidenceRequest {
    std::string candidates_json;
    std::string selection_json;
    int max_items = 10;
    int max_bytes = 12000;
};

struct SocialAnswerPromptRequest {
    std::string question;
    std::string options_json;
    std::string block;
    std::string as_of;
    std::string instruction;
    std::string frames_json;
};

// Evidence combination (pool assembly, prompt rendering, and budgeted packing).
std::string evidence_candidate_pool(const CandidatePoolRequest& request);
std::string evidence_selection_prompt(const SelectionPromptRequest& request);
std::string pack_evidence(const PackEvidenceRequest& request);
std::string evidence_combination_prompt(const CombinationPromptRequest& request);

// Multi-session evidence coverage and query-group interleaving.
bool evidence_needs_synthesis(const std::string& question);
std::string evidence_coverage_query(const std::string& question);
int evidence_candidate_priority(const CandidatePriorityRequest& request);
std::string select_evidence_context(const SelectContextRequest& request);
std::string merge_evidence_queries(const MergeEvidenceRequest& request);
std::string evidence_answer_guidance(const std::string& question);

// Source-grounded social evidence framing and prompt rendering.
std::vector<std::string> social_option_holders(
    const std::string& options_json,
    const std::vector<std::string>& allowed_holders);
std::string social_selection_prompt(const SelectionPromptRequest& request);
std::string pack_social_evidence(const PackSocialEvidenceRequest& request);
std::string social_answer_prompt(const SocialAnswerPromptRequest& request);

}  // namespace starling::retrieval
