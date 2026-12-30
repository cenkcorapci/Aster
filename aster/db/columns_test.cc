// Columns, full-text search, sparse vectors and expiry in a Db, compared with a
// map that is obviously right.

#include <gtest/gtest.h>
#include <cstring>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>

#include "aster/columns/column.h"
#include "aster/columns/postings.h"
#include "aster/db/db.h"
#include "aster/db/db_test_util.h"
#include "aster/db/row_codec.h"
#include "aster/vector/distance.h"

namespace aster {
namespace {

enum Columns : size_t { kPrice, kTitle, kBody, kSplade };

std::vector<ColumnInfo> TestColumns() {
  return {{"price", ColumnType::kFloat},
          {"title", ColumnType::kString},
          {"body", ColumnType::kText, true},
          {"splade", ColumnType::kSparse}};
}

enum class Vectors { kNone, kOne, kNamed };
struct Config {
  const char* name;
  bool durable;
  Vectors vectors;
};

class ColumnsModel : public ::testing::TestWithParam<Config> {
 protected:
  static constexpr uint32_t kDim = 6;

  Db::Options MakeOptions() {
    Db::Options options;
    options.metric = Metric::kL2;
    if (GetParam().vectors == Vectors::kOne) options.dimension = kDim;
    if (GetParam().vectors == Vectors::kNamed) {
      for (const char* name : {"image", "words"}) {
        VectorField field;
        field.name = name;
        field.dimension = kDim / 2;
        field.metric = Metric::kL2;
        options.vectors.push_back(field);
      }
    }
    options.columns = TestColumns();
    options.memtable_flush_bytes = 30000;
    options.compaction_tier_threshold = 3;
    options.max_segments_before_compact = 6;
    options.idle_compaction_ms = 1;
    options.expiry_check_ms = 1;
    options.clock = [this] { return now_.load(); };
    if (GetParam().durable) {
      options.data_dir = dir_.path();
      options.wal_sync = SyncPolicy::kNever;
    }
    return options;
  }
  void OpenDb() {
    db_.reset();
    if (!GetParam().durable) {
      db_ = std::make_unique<Db>(MakeOptions());
      return;
    }
    auto opened = Db::Open(MakeOptions());
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    db_ = std::move(opened).value();
  }

  Row RandomRow() {
    Row row;
    row.id = "id" + std::to_string(rng_() % 200);
    row.timestamp = ++stamp_;
    if (rng_() % 8 == 0) {
      row.tombstone = true;
      return row;
    }
    if (rng_() % 3 == 0) row.expires_at = now_ + 1 + rng_() % 2000;
    if (rng_() % 2 == 0) row.tags = {"even"};
    std::normal_distribution<float> normal;
    std::vector<float> v;
    for (uint32_t d = 0; d < kDim; ++d) v.push_back(normal(rng_));
    if (GetParam().vectors == Vectors::kOne) row.vector = v;
    if (GetParam().vectors == Vectors::kNamed) {
      NamedVectors named;
      if (rng_() % 3 > 0) named["image"] = {v.begin(), v.begin() + 3};
      if (rng_() % 3 > 0) named["words"] = {v.begin() + 3, v.end()};
      EXPECT_TRUE(db_->JoinVectors(named, &row).ok());
    }
    if (rng_() % 4 > 0) {
      AppendField(kPrice, FloatValue(double(rng_() % 1000) / 10), &row.fields);
    }
    if (rng_() % 4 > 0) {
      AppendField(kTitle, "Title " + std::to_string(rng_() % 20), &row.fields);
    }
    if (rng_() % 4 > 0) {
      std::string body;
      for (size_t n = rng_() % 12; n > 0; --n) body += Word() + " ";
      AppendField(kBody, body, &row.fields);
    }
    if (rng_() % 4 > 0) {
      std::map<uint32_t, float> weights;
      for (size_t n = 1 + rng_() % 6; n > 0; --n) {
        weights[rng_() % 30] = float(rng_() % 64 + 1) / 16;
      }
      SparseVector sparse;
      for (const auto& [i, w] : weights) {
        sparse.indices.push_back(i);
        sparse.values.push_back(w);
      }
      AppendField(kSplade, SparseValue(sparse).value(), &row.fields);
    }
    return row;
  }
  std::string Word() { return "word" + std::to_string(rng_() % 25); }

  static std::set<std::string> WordsOf(const Row& row) {
    std::set<std::string> words;
    std::string word;
    for (char c : std::string(FindField(row.fields, kBody).value_or(""))) {
      if (c != ' ') {
        word += c;
      } else {
        words.insert(std::exchange(word, {}));
      }
    }
    return words;
  }

  void Check() {
    std::set<std::string> tags;
    if (rng_() % 3 == 0) tags = {"even"};
    std::map<std::string, const Row*> live;
    for (const auto& [id, row] : model_) {
      if (row.dead(now_)) continue;
      if (!std::includes(row.tags.begin(), row.tags.end(), tags.begin(),
                         tags.end())) {
        continue;
      }
      live[id] = &row;
    }
    const Row probe = RandomRow();
    const auto stored = db_->Get(probe.id);
    const auto it = model_.find(probe.id);
    ASSERT_EQ(stored.has_value(), it != model_.end() && !it->second.dead(now_));
    if (stored) {
      ASSERT_EQ(stored->fields, it->second.fields);
      ASSERT_EQ(stored->expires_at, it->second.expires_at);
      ASSERT_TRUE(stored->terms.empty());
    }

    // Text: the right rows, best first.
    SearchRequest request;
    request.top_k = 1000;
    request.tags = tags;
    const std::set<std::string> wanted = {Word(), Word()};
    MatchQuery match;
    match.column = "body";
    for (const std::string& w : wanted) match.text += w + ", ";
    match.all = rng_() % 2 == 0;
    request.match = {match};
    request.columns = {"title", "price"};
    std::set<std::string> expected;
    for (const auto& [id, row] : live) {
      const auto words = WordsOf(*row);
      const auto has = std::count_if(
          wanted.begin(), wanted.end(),
          [&](const std::string& w) { return words.count(w) > 0; });
      if (has >= (match.all ? int(wanted.size()) : 1)) expected.insert(id);
    }
    auto hits = db_->TrySearch(request);
    ASSERT_TRUE(hits.ok()) << hits.status().message();
    std::set<std::string> found;
    for (size_t i = 0; i < hits.value().size(); ++i) {
      const SearchHit& hit = hits.value()[i];
      found.insert(hit.id);
      if (i > 0) {
        ASSERT_LE(hit.score, hits.value()[i - 1].score);
      }
      std::string fields;
      for (size_t c : {kPrice, kTitle}) {
        if (auto v = FindField(model_[hit.id].fields, c)) {
          AppendField(c, *v, &fields);
        }
      }
      ASSERT_EQ(hit.fields, fields);
    }
    ASSERT_EQ(found.size(), hits.value().size());
    ASSERT_EQ(found, expected);
    request.top_k = 3;
    const auto best = db_->TrySearch(request).value();
    ASSERT_EQ(best.size(), std::min<size_t>(3, expected.size()));

    // Sparse: exact scores.
    match = {};
    match.column = "splade";
    std::vector<QueryTerm> terms;
    for (uint32_t i = rng_() % 7; i < 30; i += 1 + rng_() % 9) {
      match.indices.push_back(i);
      match.values.push_back(float(rng_() % 8 + 1) / 4);
      terms.push_back({i, match.values.back()});
    }
    request.match = {match};
    request.columns.clear();
    request.top_k = 1 + rng_() % 20;
    std::vector<float> scores;
    for (const auto& [id, row] : live) {
      uint32_t matched = 0;
      const auto value = FindField(row->fields, kSplade);
      const float score = value ? SparseScore(terms, *value, &matched) : 0;
      if (matched > 0) scores.push_back(score);
    }
    std::sort(scores.rbegin(), scores.rend());
    if (scores.size() > request.top_k) scores.resize(request.top_k);
    hits = db_->TrySearch(request);
    ASSERT_TRUE(hits.ok());
    ASSERT_EQ(hits.value().size(), scores.size());
    for (size_t i = 0; i < scores.size(); ++i) {
      ASSERT_FLOAT_EQ(hits.value()[i].score, scores[i]);
    }

    // Together with a vector.
    match = {};
    match.column = "body";
    match.text = *wanted.begin();
    request.match = {match};
    request.top_k = 1000;
    std::vector<float> v(kDim, 0.3f);
    if (GetParam().vectors == Vectors::kOne) request.vector = v;
    if (GetParam().vectors == Vectors::kNamed) {
      request.fields = {{"image", {0.3f, 0.3f, 0.3f}, 1.0f}};
    }
    request.fusion = rng_() % 2 == 0 ? Fusion::kRank : Fusion::kScore;
    expected.clear();
    for (const auto& [id, row] : live) {
      if (GetParam().vectors == Vectors::kOne ||
          (GetParam().vectors == Vectors::kNamed &&
           db_->SplitVectors(*row).count("image") > 0) ||
          WordsOf(*row).count(match.text) > 0) {
        expected.insert(id);
      }
    }
    hits = db_->TrySearch(request);
    ASSERT_TRUE(hits.ok()) << hits.status().message();
    found.clear();
    for (const SearchHit& hit : hits.value()) {
      found.insert(hit.id);
      const Row& row = model_[hit.id];
      for (const FieldScore& field : hit.field_scores) {
        if (field.field == "body") {
          ASSERT_TRUE(WordsOf(row).count(match.text) > 0);
        } else {
          const std::vector<float> stored =
              field.field == "vector" ? row.vector
                                      : db_->SplitVectors(row)[field.field];
          v.resize(stored.size());
          ASSERT_FLOAT_EQ(field.score, -L2Squared(v, stored));
        }
      }
    }
    ASSERT_EQ(found, expected);

    // Replication sees expired rows as deletes.
    size_t rows = 0;
    db_->ForEachRow([&](std::string_view id, const RowStamp& stamp, bool dead) {
      if (!dead) ++rows;
      const auto known = model_.find(std::string(id));
      ASSERT_TRUE(known != model_.end());
      ASSERT_EQ(stamp.timestamp, known->second.timestamp);
      ASSERT_EQ(dead, known->second.dead(now_)) << id;
    });
    ASSERT_EQ(rows,
              (size_t)std::count_if(model_.begin(), model_.end(), [&](auto& r) {
                return !r.second.dead(now_);
              }));
  }

  ScopedDir dir_;
  std::unique_ptr<Db> db_;
  std::map<std::string, Row> model_;
  std::mt19937 rng_{7};
  std::atomic<Timestamp> now_{1'700'000'000'000'000};
  Timestamp stamp_ = 0;
};

TEST_P(ColumnsModel, RandomOperations) {
  OpenDb();
  for (int step = 0; step < 6000; ++step) {
    const uint32_t what = rng_() % 1000;
    if (what < 900) {
      const Row row = RandomRow();
      ASSERT_TRUE(db_->Upsert(row).ok());
      model_[row.id] = row;
    } else if (what < 930) {
      now_ += rng_() % 500;
    } else if (what < 940) {
      ASSERT_TRUE(db_->Flush().ok());
    } else if (what < 943) {
      ASSERT_TRUE(db_->Compact().ok());
    } else if (what < 946 && GetParam().durable) {
      OpenDb();
    } else {
      ASSERT_NO_FATAL_FAILURE(Check()) << "step " << step;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    All, ColumnsModel,
    ::testing::Values(Config{"memory_none", false, Vectors::kNone},
                      Config{"memory_one", false, Vectors::kOne},
                      Config{"memory_named", false, Vectors::kNamed},
                      Config{"disk_none", true, Vectors::kNone},
                      Config{"disk_one", true, Vectors::kOne},
                      Config{"disk_named", true, Vectors::kNamed}),
    [](const auto& info) { return std::string(info.param.name); });

Row TextRow(const std::string& id, const std::string& body, Timestamp stamp) {
  Row row;
  row.id = id;
  row.timestamp = stamp;
  AppendField(kBody, body, &row.fields);
  return row;
}

TEST(Columns, ScoresStayWhenRowsMoveIntoSegments) {
  Db::Options options;
  options.columns = TestColumns();
  Db db(options);
  for (int i = 0; i < 300; ++i) {
    std::string body = "common";
    for (int k = 0; k < i % 90; ++k) body += k % 7 == 0 ? " rare" : " filler";
    ASSERT_TRUE(db.Upsert(TextRow("r" + std::to_string(i), body, i + 1)).ok());
  }
  SearchRequest request;
  request.top_k = 20;
  request.match = {{.column = "body", .text = "RARE common"}};
  const auto before = db.TrySearch(request).value();
  ASSERT_TRUE(db.Flush().ok());
  const auto after = db.TrySearch(request).value();
  ASSERT_EQ(before.size(), 20u);
  ASSERT_EQ(after.size(), 20u);
  for (size_t i = 0; i < 20; ++i) {
    EXPECT_FLOAT_EQ(before[i].score, after[i].score);
  }
}

TEST(Columns, RejectsWhatItCannotStoreOrSearch) {
  Db::Options options;
  options.columns = TestColumns();
  Db db(options);
  Row row = TextRow("a", "x", 1);
  row.vector = {1, 2};
  EXPECT_FALSE(db.Upsert(row).ok());
  row = TextRow("a", std::string(2001, 'x'), 1);
  EXPECT_FALSE(db.Upsert(row).ok());
  row = {};
  row.id = "a";
  AppendField(9, "x", &row.fields);
  EXPECT_FALSE(db.Upsert(row).ok());

  const auto fails = [&](SearchRequest request) {
    return !db.TrySearch(request).ok();
  };
  EXPECT_TRUE(fails({.match = {{.column = "nope", .text = "x"}}}));
  EXPECT_TRUE(fails({.match = {{.column = "title", .text = "x"}}}));
  EXPECT_TRUE(fails({.match = {{.column = "body"}}}));
  EXPECT_TRUE(fails({.match = {{.column = "splade", .text = "x"}}}));
  EXPECT_TRUE(fails({.match = {{.column = "splade", .indices = {1}}}}));
  EXPECT_TRUE(fails({.match = {{.column = "body", .text = "x"},
                               {.column = "body", .text = "y"}}}));
  EXPECT_TRUE(fails({.vector = {1.0f}}));
  EXPECT_TRUE(
      fails({.match = {{.column = "body", .text = "x"}}, .columns = {"nope"}}));
  std::atomic<bool> cancel{true};
  EXPECT_EQ(db.TrySearch({.match = {{.column = "body", .text = "x"}},
                          .cancel = &cancel})
                .status()
                .code(),
            StatusCode::kCancelled);
}

TEST(Columns, ExpiredRowsLeaveTheFiles) {
  ScopedDir dir;
  std::atomic<Timestamp> now{1000};
  Db::Options options;
  options.columns = TestColumns();
  options.data_dir = dir.path();
  options.expiry_check_ms = 5;
  options.clock = [&] { return now.load(); };
  auto db = Db::Open(options).value();
  for (int i = 0; i < 1000; ++i) {
    Row row = TextRow("r" + std::to_string(i), "some words", i + 1);
    if (i % 2 == 0) row.expires_at = 5'000'000;
    ASSERT_TRUE(db->Upsert(row).ok());
  }
  ASSERT_TRUE(db->Flush().ok());
  EXPECT_EQ(db->approximate_row_count(), 1000u);
  now = 5'000'000;
  EXPECT_FALSE(db->Get("r0").has_value());
  EXPECT_TRUE(db->Get("r1").has_value());
  for (int i = 0; i < 1000 && db->approximate_row_count() > 500; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(db->approximate_row_count(), 500u);
}

// A search that began before a row changed must not mix its versions: that used
// to happen with several targets, which each looked at the memtable anew.
TEST(Columns, SearchSeesOneState) {
  Db::Options options;
  options.columns = TestColumns();
  options.dimension = 2;
  options.metric = Metric::kL2;
  Db db(options);
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (Timestamp t = 1; !stop; ++t) {
      Row row = TextRow("x", t % 2 == 0 ? "even" : "odd", t);
      row.vector = {static_cast<float>(t % 2), 0.0f};
      row.tags = {t % 2 == 0 ? "even" : "odd"};
      if (t % 5 == 0) row = {.id = "x", .timestamp = t, .tombstone = true};
      EXPECT_TRUE(db.Upsert(row).ok());
      if (t % 5000 == 0) {
        EXPECT_TRUE(db.Flush().ok());
      }
    }
  });
  // Builds without optimization get through fewer.
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (int i = 0; i < 20000 && std::chrono::steady_clock::now() < end; ++i) {
    SearchRequest request;
    request.vector = {0.0f, 0.0f};
    request.tags = {"even"};
    request.match = {{.column = "body", .text = "even"}};
    request.columns = {"body"};
    const auto hits = db.TrySearch(request);
    ASSERT_TRUE(hits.ok());
    for (const SearchHit& hit : hits.value()) {
      ASSERT_EQ(hit.field_scores.size(), 2u);
      for (const FieldScore& field : hit.field_scores) {
        if (field.field == "vector") {
          ASSERT_EQ(field.score, 0.0f);
        }
      }
      ASSERT_EQ(FindField(hit.fields, kBody), "even");
    }
  }
  stop = true;
  writer.join();
}

TEST(Columns, ExpiredRowsMakeRoomInQuotas) {
  std::atomic<Timestamp> now{1000};
  Db::Options options;
  options.dimension = 1;
  options.columns = TestColumns();
  options.clock = [&] { return now.load(); };
  Db db(options);
  ResourceLimits limits;
  limits.max_vectors = 10;
  ASSERT_TRUE(db.SetResourceLimits(limits).ok());
  const auto write = [&](const std::string& id) {
    Row row;
    row.id = id;
    row.timestamp = now;
    row.vector = {1};
    row.expires_at = now + 100;
    return db.Upsert(row);
  };
  // As many as fit, over and over, wherever the old ones are. A full
  // collection is counted again at most once a second.
  const auto eventually = [&](const std::string& id) {
    for (int i = 0; i < 300; ++i) {
      if (write(id).ok()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
  };
  for (int round = 0; round < 3; ++round) {
    for (int i = 0; i < 10; ++i) {
      ASSERT_TRUE(eventually(std::to_string(round) + "_" + std::to_string(i)))
          << round << ' ' << i;
    }
    EXPECT_EQ(write("one more").code(), StatusCode::kResourceExhausted);
    now += 1000;
    if (round == 0) {
      ASSERT_TRUE(db.Flush().ok());
    }
  }
  for (int i = 0; i < 30; ++i) {
    ASSERT_TRUE(eventually("same")) << i;
    now += 1000;
  }
}

TEST(Columns, ManyTermsAllHaveToMatch) {
  Db::Options options;
  options.columns = TestColumns();
  Db db(options);
  const auto indices = [](uint32_t n) {
    std::vector<uint32_t> out(n);
    for (uint32_t i = 0; i < n; ++i) out[i] = n * 10000 + i;
    return out;
  };
  const std::vector<uint32_t> counts = {255, 256, 257, 4096};
  for (const uint32_t n : counts) {
    Row row;
    row.id = std::to_string(n);
    row.timestamp = 1;
    AppendField(kSplade,
                SparseValue({indices(n), std::vector<float>(n, 1.0f)}).value(),
                &row.fields);
    ASSERT_TRUE(db.Upsert(row).ok());
  }
  for (const bool flushed : {false, true}) {
    if (flushed) {
      ASSERT_TRUE(db.Flush().ok());
    }
    for (const uint32_t n : counts) {
      const auto hits =
          db.TrySearch({.match = {{.column = "splade",
                                   .indices = indices(n),
                                   .values = std::vector<float>(n, 1.0f),
                                   .all = true}}});
      ASSERT_TRUE(hits.ok());
      EXPECT_EQ(hits.value().size(), 1u) << n << ' ' << flushed;
    }
  }
}

TEST(Columns, TombstonesHaveNoValues) {
  Db::Options options;
  options.columns = TestColumns();
  Db db(options);
  ASSERT_TRUE(db.Upsert(TextRow("b", "x", 1)).ok());
  std::string damaged;
  AppendVarint(uint64_t{1} << 63, &damaged);
  damaged += std::string(40, '\1');
  for (const std::string& value : {SparseValue({{5}, {1}}).value(), damaged}) {
    Row row;
    row.id = "a";
    row.timestamp = 1;
    row.tombstone = true;
    row.expires_at = 5;
    AppendField(kSplade, value, &row.fields);
    ASSERT_TRUE(db.Upsert(row).ok());
    ASSERT_TRUE(db.Flush().ok());
    const auto hits = db.TrySearch(
        {.match = {{.column = "splade", .indices = {5}, .values = {1}}}});
    ASSERT_TRUE(hits.ok());
    EXPECT_TRUE(hits.value().empty());
  }
}

// Merges have to split their output where the bytes are, not evenly.
TEST(Columns, MergesKeepToTheLargestSegment) {
  ScopedDir dir;
  Db::Options options;
  options.data_dir = dir.path();
  options.wal_sync = SyncPolicy::kNever;
  options.columns = {{"raw", ColumnType::kJson}};
  options.max_segment_bytes = 1 << 20;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  auto db = Db::Open(options).value();
  std::mt19937 rng(1);
  for (int round = 0; round < 4; ++round) {
    for (int i = 0; i < 2000; ++i) {
      Row row;
      row.id = (i < 30 ? "a" : "b") + std::to_string(i) + "_" +
               std::to_string(round);
      row.timestamp = 1;
      std::string text = "\"";
      for (int k = i < 30 ? 30000 : 10; k > 0; --k) {
        text += static_cast<char>('a' + rng() % 26);
      }
      AppendField(0, text + '"', &row.fields);
      ASSERT_TRUE(db->Upsert(row).ok());
    }
    ASSERT_TRUE(db->Flush().ok());
  }
  ASSERT_TRUE(db->Compact().ok());
  EXPECT_EQ(db->approximate_row_count(), 8000u);
  size_t files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir.path())) {
    if (entry.path().extension() != ".ast") continue;
    ++files;
    EXPECT_LT(entry.file_size(), 1.3 * (1 << 20)) << entry.path();
  }
  EXPECT_GT(files, 2u);
}

// The statistics must hold on to the segments that they read.
TEST(Columns, StatisticsWhileWriting) {
  Db::Options options;
  options.columns = TestColumns();
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  Db db(options);
  std::atomic<bool> stop{false};
  std::vector<std::thread> readers;
  for (int i = 0; i < 2; ++i) {
    readers.emplace_back([&] {
      while (!stop) (void)db.column_bytes();
    });
  }
  for (int i = 0; i < 1500; ++i) {
    ASSERT_TRUE(db.Upsert(TextRow(std::to_string(i), "words", i + 1)).ok());
    ASSERT_TRUE(db.Flush().ok());
    if (i % 300 == 299) {
      ASSERT_TRUE(db.Compact().ok());
    }
  }
  stop = true;
  for (std::thread& reader : readers) reader.join();
}

// Releases before 1.9 read the size of the vector there. This one cannot be, so
// they refuse the row instead of keeping it forever and without its columns.
TEST(RowCodec, OlderReleasesRefuseWhatTheyWouldLose) {
  Row row;
  row.id = "a";
  row.timestamp = 7;
  row.vector = {1, 2};
  row.tags = {"t"};
  const size_t size_at = 4 + 1 + 8 + 8 + 1;
  const auto size_in = [&](const std::string& bytes) {
    uint32_t size;
    std::memcpy(&size, bytes.data() + size_at, 4);
    return size;
  };
  std::string plain;
  EncodeRow(row, &plain);
  EXPECT_EQ(size_in(plain), 2u);
  for (const bool expires : {false, true}) {
    Row extended = row;
    if (expires) {
      extended.expires_at = 9;
    } else {
      AppendField(0, "x", &extended.fields);
    }
    std::string bytes;
    EncodeRow(extended, &bytes);
    EXPECT_EQ(size_in(bytes), 0xFFFFFFFFu);
    const auto back = DecodeRow(bytes);
    ASSERT_TRUE(back.ok());
    EXPECT_EQ(back.value().vector, row.vector);
    EXPECT_EQ(back.value().tags, row.tags);
    EXPECT_EQ(back.value().fields, extended.fields);
    EXPECT_EQ(back.value().expires_at, extended.expires_at);
    for (size_t n = 0; n < bytes.size(); ++n) {
      EXPECT_FALSE(DecodeRow(std::string_view(bytes).substr(0, n)).ok()) << n;
    }
  }
}

}  // namespace
}  // namespace aster
