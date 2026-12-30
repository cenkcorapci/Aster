#include "aster/query/refine.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace aster {
namespace {

using Op = Refinement::Op;
using Function = Refinement::Function;

// One row, as somebody who does not know the encoding sees it.
struct Plain {
  std::string id;
  float score = 0;
  std::optional<int64_t> n;
  std::optional<std::string> s;
};

ColumnSchema Schema() {
  return ColumnSchema::Make({{"unused", ColumnType::kText},
                             {"n", ColumnType::kInt},
                             {"s", ColumnType::kString}})
      .value();
}

SearchHit HitOf(const Plain& row) {
  SearchHit hit;
  hit.id = row.id;
  hit.score = row.score;
  AppendField(0, "text that nobody asked for", &hit.fields);
  if (row.n) AppendField(1, IntValue(*row.n), &hit.fields);
  if (row.s) AppendField(2, *row.s, &hit.fields);
  return hit;
}

std::string Ids(const std::vector<SearchHit>& hits) {
  std::string out;
  for (const SearchHit& hit : hits) out += hit.id + " ";
  return out;
}

TEST(Refine, DoesTheSameAsAPlainLoop) {
  std::mt19937 rng(3);
  const ColumnSchema schema = Schema();
  for (int round = 0; round < 3000; ++round) {
    std::vector<Plain> rows(rng() % 40);
    std::vector<SearchHit> hits;
    for (size_t i = 0; i < rows.size(); ++i) {
      rows[i].id = std::to_string(i);
      rows[i].score = static_cast<float>(100 - i / 2);  // with ties
      if (rng() % 4 != 0) rows[i].n = static_cast<int64_t>(rng() % 7) - 3;
      if (rng() % 4 != 0)
        rows[i].s = std::string(1, static_cast<char>('a' + rng() % 4));
      hits.push_back(HitOf(rows[i]));
    }
    Refinement refinement;
    const size_t offset = rng() % 4;
    const size_t limit = 1 + rng() % 8;

    if (rng() % 2 == 0) {
      const auto least = static_cast<int64_t>(rng() % 7) - 3;
      refinement.where = {
          {{1, Op::kGe, {IntValue(least)}}, {2, Op::kNotIn, {"a", "z"}}}};
      const bool or_missing = rng() % 2 == 0;
      if (or_missing) refinement.where.push_back({{1, Op::kMissing}});
      std::erase_if(rows, [&](const Plain& row) {
        const bool first = row.n && *row.n >= least && row.s && *row.s != "a";
        return !first && !(or_missing && !row.n);
      });
    }
    if (rng() % 2 == 0) {
      const bool down = rng() % 2 == 0;
      refinement.sort = {{2, false}, {1, down}};
      std::stable_sort(
          rows.begin(), rows.end(), [&](const Plain& a, const Plain& b) {
            // Rows without a value last, in either direction.
            const auto s = [](const Plain& r) { return r.s.value_or("~"); };
            if (s(a) != s(b)) return s(a) < s(b);
            const int64_t none = 1000;
            const auto n = [&](const Plain& r) {
              return r.n ? (down ? -*r.n : *r.n) : none;
            };
            return n(a) < n(b);
          });
    }
    std::string expected;
    if (rng() % 2 == 0) {
      refinement.group_by = 2;
      refinement.group_size = 1 + rng() % 3;
      refinement.aggregates = {
          {"rows", Function::kCount, Refinement::kNoColumn},
          {"n", Function::kCount, 1},
          {"sum", Function::kSum, 1},
          {"least", Function::kMin, 1}};
      std::vector<std::vector<Plain>> groups;
      for (const Plain& row : rows) {
        const auto same =
            std::find_if(groups.begin(), groups.end(),
                         [&](const auto& g) { return g[0].s == row.s; });
        if (same == groups.end()) {
          groups.push_back({row});
        } else {
          same->push_back(row);
        }
      }
      const RefinedHits got =
          Refine(refinement, schema, std::move(hits), offset, limit);
      EXPECT_EQ(got.full, groups.size() >= offset + limit);
      size_t g = 0;
      for (size_t i = offset; i < std::min(groups.size(), offset + limit);
           ++i, ++g) {
        ASSERT_LT(g, got.groups.size());
        const HitGroup& group = got.groups[g];
        EXPECT_EQ(group.value, groups[i][0].s);
        EXPECT_EQ(group.count, groups[i].size());
        EXPECT_EQ(group.hits,
                  std::min<size_t>(groups[i].size(), refinement.group_size));
        for (size_t k = 0; k < group.hits; ++k)
          expected += groups[i][k].id + " ";
        int64_t count = 0, sum = 0, least = 100;
        for (const Plain& row : groups[i]) {
          if (!row.n) continue;
          ++count, sum += *row.n, least = std::min(least, *row.n);
        }
        EXPECT_EQ(IntOf(*group.aggregates[0].value),
                  static_cast<int64_t>(groups[i].size()));
        EXPECT_EQ(IntOf(*group.aggregates[1].value), count);
        EXPECT_EQ(IntOf(*group.aggregates[2].value), sum);
        EXPECT_EQ(group.aggregates[3].value.has_value(), count > 0);
        if (count > 0) EXPECT_EQ(IntOf(*group.aggregates[3].value), least);
      }
      EXPECT_EQ(g, got.groups.size());
      ASSERT_EQ(Ids(got.hits), expected) << round;
      continue;
    }
    for (size_t i = offset; i < std::min(rows.size(), offset + limit); ++i) {
      expected += rows[i].id + " ";
    }
    const RefinedHits got =
        Refine(refinement, schema, std::move(hits), offset, limit);
    ASSERT_EQ(Ids(got.hits), expected) << round;
    EXPECT_EQ(got.full, rows.size() >= offset + limit);
    EXPECT_TRUE(got.groups.empty());
  }
}

TEST(Refine, LargeSumsStayRight) {
  const ColumnSchema schema = Schema();
  Refinement refinement;
  refinement.aggregates = {{"sum", Function::kSum, 1},
                           {"mean", Function::kAvg, 1}};
  std::vector<SearchHit> hits;
  for (int i = 0; i < 3; ++i) {
    hits.push_back(HitOf({std::to_string(i), 1, INT64_MAX, std::nullopt}));
  }
  hits.push_back(HitOf({"3", 1, -INT64_MAX, std::nullopt}));
  hits.push_back(HitOf({"4", 1, -INT64_MAX, std::nullopt}));
  auto got = Refine(refinement, schema, hits, 0, 1).groups.at(0);
  EXPECT_EQ(got.aggregates[0].type, ColumnType::kInt);
  EXPECT_EQ(IntOf(*got.aggregates[0].value), INT64_MAX);
  hits.resize(3);  // too much for an int
  got = Refine(refinement, schema, hits, 0, 1).groups.at(0);
  EXPECT_EQ(got.aggregates[0].type, ColumnType::kFloat);
  EXPECT_DOUBLE_EQ(FloatOf(*got.aggregates[0].value),
                   3.0 * 9223372036854775807.0);
  EXPECT_DOUBLE_EQ(FloatOf(*got.aggregates[1].value), 9223372036854775807.0);
}

}  // namespace
}  // namespace aster
