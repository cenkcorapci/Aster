#pragma once

// Checks that HNSW finds enough of what an exact search finds, over synthetic
// vectors. Used by the recall_gate binary and its test, which run in CI.

#include <string_view>

namespace aster {
namespace recall_gate {

// ASTER_RECALL_SCALE if it is set, else `fallback`, else "pr".
std::string_view ScaleFromEnvOrDefault(const char* fallback);

// `scale` is "nightly" (or "large"); anything else means "pr".
// Runs SIFT-like (L2, 128-d) and GloVe-like (cosine, 100-d) subsets.
// Asserts mean recall@10 >= 0.95 at ef_search=128 vs exact. Prints lines
// when `print` is true. Returns false if either corpus fails the floor.
bool Run(std::string_view scale, bool print);

}  // namespace recall_gate
}  // namespace aster
