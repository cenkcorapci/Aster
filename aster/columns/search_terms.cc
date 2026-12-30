// Row::terms is a flat string that is read in place, without a copy.

#include "aster/columns/search_terms.h"

#include <algorithm>
#include <utility>

#include "aster/columns/bit_pack.h"

namespace aster {
namespace {

// Row::terms, per column: [u8 column][u32 length][u32 n][u64 term x n]
// [u8 count x n]. Columns and terms are ascending.
constexpr size_t kHeadBytes = 9;

}  // namespace

bool RowTerms::Find(std::string_view terms, size_t column, RowTerms* out) {
  while (terms.size() >= kHeadBytes) {
    const auto* p = reinterpret_cast<const uint8_t*>(terms.data());
    out->length_ = LoadLe<uint32_t>(p + 1);
    out->size_ = LoadLe<uint32_t>(p + 5);
    out->data_ = p + kHeadBytes;
    const size_t bytes = kHeadBytes + size_t{out->size_} * 9;
    if (bytes > terms.size() || p[0] > column) return false;
    if (p[0] == column) return true;
    terms.remove_prefix(bytes);
  }
  return false;
}

uint64_t RowTerms::term(uint32_t i) const {
  return LoadLe<uint64_t>(data_ + size_t{i} * 8);
}

uint32_t RowTerms::count(uint32_t i) const {
  return data_[size_t{size_} * 8 + i];
}

uint32_t RowTerms::CountOf(uint64_t wanted) const {
  uint32_t low = 0, high = size_;
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    if (term(middle) < wanted) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return low < size_ && term(low) == wanted ? count(low) : 0;
}

SearchTerms::SearchTerms(const ColumnSchema& schema) {
  for (const ColumnInfo& column : schema.columns()) {
    analyzers_.push_back(
        column.search ? std::make_unique<TextAnalyzer>(column.text) : nullptr);
    any_ = any_ || column.search;
  }
}

std::string SearchTerms::Of(std::string_view fields) const {
  std::string out;
  if (!any_) return out;
  FieldReader reader(fields);
  size_t column = 0;
  std::string_view value;
  while (reader.Next(&column, &value)) {
    const TextAnalyzer* analyzer = this->analyzer(column);
    if (analyzer == nullptr) continue;
    uint32_t length = 0;
    const std::vector<TermCount> terms = analyzer->Analyze(value, &length);
    if (terms.empty()) continue;
    out.reserve(out.size() + kHeadBytes + terms.size() * 9);
    out.push_back(static_cast<char>(column));
    AppendLe(length, &out);
    AppendLe(static_cast<uint32_t>(terms.size()), &out);
    for (const TermCount& t : terms) AppendLe(t.term, &out);
    for (const TermCount& t : terms) {
      out.push_back(static_cast<char>(std::min(t.count, kMaxTermCount)));
    }
  }
  return out;
}

SegmentColumns::SegmentColumns(const ColumnSchema& schema, uint32_t rows)
    : store_(schema.columns()) {
  for (size_t i = 0; i < schema.columns().size(); ++i) {
    const ColumnInfo& column = schema.columns()[i];
    if (!column.searchable()) continue;
    const bool text = column.type != ColumnType::kSparse;
    (text ? texts_ : sparse_).emplace_back(i, PostingBuilder(text, rows));
  }
}

void SegmentColumns::Add(std::string_view fields, std::string_view terms,
                         uint64_t expires_at) {
  store_.Add(fields, expires_at);
  std::vector<TermCount> counts;
  for (auto& [column, builder] : texts_) {
    RowTerms row;
    if (!RowTerms::Find(terms, column, &row)) continue;
    counts.clear();
    for (uint32_t i = 0; i < row.size(); ++i) {
      counts.push_back({row.term(i), row.count(i)});
    }
    builder.AddText(next_, counts, row.length());
  }
  for (auto& [column, builder] : sparse_) {
    if (const auto value = FindField(fields, column)) {
      builder.AddSparse(next_, *value);
    }
  }
  ++next_;
}

std::string SegmentColumns::Finish() && {
  for (auto* builders : {&texts_, &sparse_}) {
    for (auto& [column, builder] : *builders) {
      store_.AddPostings(column, std::move(builder).Finish());
    }
  }
  return std::move(store_).Finish();
}

}  // namespace aster
