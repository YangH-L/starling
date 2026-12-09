#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace starling::extractor {

struct ExtractionAttemptDiagnostic {
    int attempt = 0;        // 1-based within the channel
    int batch_index = -1;   // -1 for unbatched extraction
    std::string status;     // empty / filtered / candidates / failed (before storage)
    bool terminal = false;  // successful extraction ended this retry loop
    bool retry_scheduled = false; // another attempt was actually made for this loop
    // Rows in the decoded array, before row-level filtering; absent if no array was decoded.
    std::optional<std::size_t> candidate_count;
    // Rows surviving extraction (including semantic admission), before write-time validation.
    std::size_t retained_count = 0;
    std::string error_kind;
    std::string error_detail;
};

// Per-channel result for this remember call. The legacy pipeline statuses and
// aggregate RememberOutcome fields are kept separately for existing consumers.
struct ExtractionChannelOutcome {
    std::string status;     // empty / filtered / idempotent / failed / stored / partial
    std::string run_id;     // pipeline ledger run, when the channel uses one
    std::size_t stored_count = 0;   // newly inserted statements (not returned legacy IDs)
    std::size_t replayed_count = 0; // candidates skipped because their span had already succeeded
    std::size_t stored_review_duplicates = 0; // subset of stored_count, forced to review_requested
    std::map<std::string, std::size_t> filtered_by_reason;
    std::string failure_kind;
    std::string failure_detail;
    std::string skip_reason; // whole-request replay; no original per-channel counts inferred
    std::vector<ExtractionAttemptDiagnostic> attempts;

    void complete() {
        if (stored_count > 0) {
            status = filtered_by_reason.empty() ? "stored" : "partial";
        } else if (replayed_count > 0) {
            status = filtered_by_reason.empty() ? "idempotent" : "partial";
        } else {
            status = filtered_by_reason.empty() ? "empty" : "filtered";
        }
    }
};

}  // namespace starling::extractor
