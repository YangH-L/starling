#pragma once
#include <string>
#include <string_view>
namespace starling::schema {
// Deterministic theme-surface normalization for grounding. Runs BEFORE
// canonicalize_object (which is unchanged). Lowercases, strips a leading article
// (the/a/an), and conservatively singularizes. Applied ONLY to entity/string
// theme object_values (NOT numbers/datetimes/refs). Idempotent.
// Disable inflection for opaque names/identifiers; case/article folding remains.
std::string normalize_theme(std::string_view surface, bool singularize_plurals = true);
}  // namespace starling::schema
