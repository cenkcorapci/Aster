#pragma once

// Cuts texts and queries into words for full-text search, with the settings
// described in docs/columns.md, "Full-text search". The words of stored texts
// and of queries go through the same steps, or they would not match.

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "aster/columns/column.h"
#include "aster/core/status.h"

namespace aster {

// A term of a text and how often it is there. Terms are known by their hash
// only: with 64 bits, two of a million different words are the same with a
// probability of one in 37 million, and no dictionary has to be stored.
struct TermCount {
  uint64_t term = 0;
  uint32_t count = 0;
};

// Cuts text into terms as the options of a column say. Thread-safe.
class TextAnalyzer {
 public:
  explicit TextAnalyzer(TextOptions options);

  const TextOptions& options() const { return options_; }

  // The words of a text after all steps, in order; prefixes of words as well
  // when the column is searched by them. For display and tests.
  std::vector<std::string> Words(std::string_view text) const;
  // Distinct terms of a stored text, ascending. *length: how many there are in
  // all, not counting prefixes.
  std::vector<TermCount> Analyze(std::string_view text, uint32_t* length) const;
  // Distinct terms that a query asks for. Without prefixes: a stored word has
  // its own in the index, so a query for the beginning finds it.
  std::vector<TermCount> AnalyzeQuery(std::string_view text) const;

  // "english", "turkish", ... ; false if there is no such list.
  static bool HasStopwords(std::string_view name);
  static std::vector<std::string> StopwordLists();

 private:
  // Calls `sink` with every word that is left after all steps.
  template <typename Sink>
  void ForEachWord(std::string_view text, const Sink& sink) const;

  TextOptions options_;
  std::unordered_set<std::string> stopwords_;
};

// Porter's stemmer for English words in lower case: "connections" -> "connect".
std::string StemEnglish(std::string word);

}  // namespace aster
