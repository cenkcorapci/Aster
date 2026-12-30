// Refine() works in steps: take out the values, filter, sort, group, and build
// the result. Until the last one it moves only row numbers, as the values are
// views into the hits.

#include "aster/query/refine.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <utility>

namespace aster {
namespace {

using Op = Refinement::Op;
using Function = Refinement::Function;
using Value = std::optional<std::string_view>;

// `listed`: the values of kIn and kNotIn, ascending.
bool Meets(const Refinement::Condition& condition,
           const std::vector<std::string_view>& listed, ColumnType type,
           Value value) {
  if (condition.op == Op::kMissing) return !value;
  if (condition.op == Op::kPresent) return value.has_value();
  // As in SQL, a row without a value meets nothing else, not even "ne".
  if (!value) return false;
  const auto equals = [&](const std::string& other) {
    return CompareValues(type, *value, other) == 0;
  };
  if (condition.op == Op::kIn || condition.op == Op::kNotIn) {
    const bool found =
        std::binary_search(listed.begin(), listed.end(), *value,
                           [&](std::string_view a, std::string_view b) {
                             return CompareValues(type, a, b) < 0;
                           });
    return found == (condition.op == Op::kIn);
  }
  const std::string& other = condition.values[0];
  switch (condition.op) {
    case Op::kEq:
      return equals(other);
    case Op::kNe:
      return !equals(other);
    case Op::kLt:
      return CompareValues(type, *value, other) < 0;
    case Op::kLe:
      return CompareValues(type, *value, other) <= 0;
    case Op::kGt:
      return CompareValues(type, *value, other) > 0;
    case Op::kGe:
      return CompareValues(type, *value, other) >= 0;
    case Op::kPrefix:
      return value->starts_with(other);
    case Op::kContains:
      return value->find(other) != std::string_view::npos;
    default:
      return false;
  }
}

double ToDouble(ColumnType type, std::string_view value) {
  switch (type) {
    case ColumnType::kInt:
      return static_cast<double>(IntOf(value));
    case ColumnType::kFloat:
      return FloatOf(value);
    default:
      return std::strtod(std::string(value).c_str(), nullptr);
  }
}

// Computes one aggregate of one group.
class Accumulator {
 public:
  Accumulator(const Refinement::Aggregate& aggregate,
              const ColumnSchema& schema)
      : function_(aggregate.function),
        type_(aggregate.column == Refinement::kNoColumn
                  ? ColumnType::kInt
                  : schema.columns()[aggregate.column].type) {}

  void Add(std::string_view value) {
    ++count_;
    switch (function_) {
      case Function::kCount:
        return;
      case Function::kMin:
        if (count_ == 1 || CompareValues(type_, value, best_) < 0)
          best_ = value;
        return;
      case Function::kMax:
        if (count_ == 1 || CompareValues(type_, value, best_) > 0)
          best_ = value;
        return;
      case Function::kSum:
      case Function::kAvg:
        if (type_ == ColumnType::kBigNumber) {
          number_ = AddNumbers(number_, value);
        } else if (type_ == ColumnType::kInt) {
          // At most 2^14 candidates: far from the limits of 128 bits.
          whole_ += IntOf(value);
        } else {
          sum_ += FloatOf(value);
        }
        return;
    }
  }
  void AddRow() { ++count_; }

  HitGroup::Number Take() const {
    using Limits = std::numeric_limits<int64_t>;
    switch (function_) {
      case Function::kCount:
        return {ColumnType::kInt, IntValue(count_)};
      case Function::kMin:
      case Function::kMax:
        if (count_ == 0) return {type_, std::nullopt};
        return {type_, std::string(best_)};
      case Function::kSum:
        if (type_ == ColumnType::kBigNumber) return {type_, number_};
        if (type_ == ColumnType::kFloat) return Float(sum_);
        if (whole_ < Limits::min() || whole_ > Limits::max()) {
          return Float(static_cast<double>(whole_));
        }
        return {type_, IntValue(static_cast<int64_t>(whole_))};
      case Function::kAvg:
        break;
    }
    if (count_ == 0) return {ColumnType::kFloat, std::nullopt};
    const double sum = type_ == ColumnType::kBigNumber
                           ? ToDouble(type_, number_)
                       : type_ == ColumnType::kInt ? static_cast<double>(whole_)
                                                   : sum_;
    return Float(sum / static_cast<double>(count_));
  }

 private:
  static HitGroup::Number Float(double value) {
    if (!std::isfinite(value)) return {ColumnType::kFloat, std::nullopt};
    return {ColumnType::kFloat, FloatValue(value)};
  }

  Function function_;
  ColumnType type_;
  int64_t count_ = 0;
  std::string_view best_;  // for kMin and kMax; a view into a hit
  std::string number_ = "0";
  __extension__ __int128 whole_ = 0;
  double sum_ = 0;
};

}  // namespace

std::vector<size_t> Refinement::Columns() const {
  std::vector<size_t> out;
  for (const auto& all : where) {
    for (const Condition& condition : all) out.push_back(condition.column);
  }
  for (const SortKey& key : sort) {
    if (key.column != SortKey::kScore) out.push_back(key.column);
  }
  if (group_by) out.push_back(*group_by);
  for (const Aggregate& aggregate : aggregates) {
    if (aggregate.column != kNoColumn) out.push_back(aggregate.column);
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

RefinedHits Refine(const Refinement& refinement, const ColumnSchema& schema,
                   std::vector<SearchHit> candidates, size_t offset,
                   size_t limit, const std::atomic<bool>* cancel) {
  // The values that are used, taken out once: values[row * columns + slot].
  const std::vector<size_t> columns = refinement.Columns();
  std::vector<size_t> slots(schema.columns().size(), 0);
  for (size_t i = 0; i < columns.size(); ++i) slots[columns[i]] = i;
  const auto type_of = [&](size_t column) {
    return schema.columns()[column].type;
  };
  std::vector<Value> values(candidates.size() * columns.size());
  for (size_t row = 0; row < candidates.size(); ++row) {
    FieldReader fields(candidates[row].fields);
    size_t column;
    std::string_view value;
    while (fields.Next(&column, &value)) {
      if (std::binary_search(columns.begin(), columns.end(), column)) {
        values[row * columns.size() + slots[column]] = value;
      }
    }
  }
  const auto value_of = [&](size_t row, size_t column) -> const Value& {
    return values[row * columns.size() + slots[column]];
  };

  std::vector<size_t> rows(candidates.size());
  std::iota(rows.begin(), rows.end(), size_t{0});
  if (!refinement.where.empty()) {
    // A condition with its list sorted once for all rows.
    struct Test {
      const Refinement::Condition* condition;
      std::vector<std::string_view> listed;
    };
    std::vector<std::vector<Test>> any;
    for (const auto& all : refinement.where) {
      std::vector<Test>& tests = any.emplace_back();
      for (const Refinement::Condition& condition : all) {
        Test& test = tests.emplace_back(Test{&condition, {}});
        if (condition.op != Op::kIn && condition.op != Op::kNotIn) continue;
        test.listed.assign(condition.values.begin(), condition.values.end());
        const ColumnType type = type_of(condition.column);
        std::sort(test.listed.begin(), test.listed.end(),
                  [&](std::string_view a, std::string_view b) {
                    return CompareValues(type, a, b) < 0;
                  });
      }
    }
    bool stopped = false;
    std::erase_if(rows, [&](size_t row) {
      if (row % 64 == 0 && cancel != nullptr && *cancel) stopped = true;
      if (stopped) return true;
      return std::none_of(any.begin(), any.end(), [&](const auto& all) {
        return std::all_of(all.begin(), all.end(), [&](const Test& test) {
          const size_t column = test.condition->column;
          return Meets(*test.condition, test.listed, type_of(column),
                       value_of(row, column));
        });
      });
    });
  }
  if (!refinement.sort.empty()) {
    // Stable: rows with the same values stay in the order of their scores.
    std::stable_sort(rows.begin(), rows.end(), [&](size_t a, size_t b) {
      for (const Refinement::SortKey& key : refinement.sort) {
        if (key.column == Refinement::SortKey::kScore) {
          const float x = candidates[a].score;
          const float y = candidates[b].score;
          if (x != y) return key.descending ? x > y : x < y;
          continue;
        }
        const Value& x = value_of(a, key.column);
        const Value& y = value_of(b, key.column);
        if (x.has_value() != y.has_value()) return x.has_value();
        if (!x) continue;
        const int order = CompareValues(type_of(key.column), *x, *y);
        if (order != 0) return key.descending ? order > 0 : order < 0;
      }
      return false;
    });
  }

  RefinedHits out;
  if (!refinement.group_by && refinement.aggregates.empty()) {
    out.full = rows.size() >= offset + limit;
    for (size_t i = offset; i < std::min(rows.size(), offset + limit); ++i) {
      out.hits.push_back(std::move(candidates[rows[i]]));
    }
    return out;
  }

  // Without group_by, all rows form one group, which gives the aggregates.
  struct Group {
    Value value;
    std::vector<size_t> rows;  // to return
    uint64_t count = 0;
    std::vector<Accumulator> aggregates;
  };
  const size_t per_group =
      refinement.group_by ? refinement.group_size : offset + limit;
  std::vector<Group> groups;
  std::unordered_map<std::string_view, size_t> by_value;
  std::optional<size_t> without_value;
  for (const size_t row : rows) {
    size_t index = 0;
    if (refinement.group_by) {
      const Value& value = value_of(row, *refinement.group_by);
      if (value) {
        // Equal numbers have the same bytes, except for the two zeros.
        const bool zero = type_of(*refinement.group_by) == ColumnType::kFloat &&
                          FloatOf(*value) == 0.0;
        static const std::string kZero = FloatValue(0.0);
        index = by_value
                    .try_emplace(zero ? std::string_view(kZero) : *value,
                                 groups.size())
                    .first->second;
      } else {
        if (!without_value) without_value = groups.size();
        index = *without_value;
      }
    }
    if (index == groups.size()) {
      Group& added = groups.emplace_back();
      if (refinement.group_by)
        added.value = value_of(row, *refinement.group_by);
      for (const Refinement::Aggregate& aggregate : refinement.aggregates) {
        added.aggregates.emplace_back(aggregate, schema);
      }
    }
    Group& group = groups[index];
    ++group.count;
    if (group.rows.size() < per_group) group.rows.push_back(row);
    for (size_t i = 0; i < group.aggregates.size(); ++i) {
      const size_t column = refinement.aggregates[i].column;
      if (column == Refinement::kNoColumn) {
        group.aggregates[i].AddRow();
      } else if (const Value& value = value_of(row, column)) {
        group.aggregates[i].Add(*value);
      }
    }
  }

  size_t begin = 0;
  size_t end = groups.size();
  if (refinement.group_by) {
    out.full = groups.size() >= offset + limit;
    begin = std::min(offset, groups.size());
    end = std::min(offset + limit, groups.size());
  } else {
    out.full = rows.size() >= offset + limit;
    if (groups.empty()) {  // sums over nothing
      Group& none = groups.emplace_back();
      for (const Refinement::Aggregate& aggregate : refinement.aggregates) {
        none.aggregates.emplace_back(aggregate, schema);
      }
      end = 1;
    }
    std::vector<size_t>& kept = groups[0].rows;
    kept.erase(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(
                                                std::min(offset, kept.size())));
  }
  // The groups' values point into the hits, which move last.
  for (size_t i = begin; i < end; ++i) {
    const Group& group = groups[i];
    HitGroup& described = out.groups.emplace_back();
    if (group.value) described.value = std::string(*group.value);
    described.hits = static_cast<uint32_t>(group.rows.size());
    described.count = group.count;
    for (const Accumulator& a : group.aggregates) {
      described.aggregates.push_back(a.Take());
    }
  }
  for (size_t i = begin; i < end; ++i) {
    for (const size_t row : groups[i].rows) {
      out.hits.push_back(std::move(candidates[row]));
    }
  }
  return out;
}

}  // namespace aster
