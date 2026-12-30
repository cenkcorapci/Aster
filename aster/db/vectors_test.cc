// Metrics, index kinds, named vectors and searches over them, each compared to
// a brute-force reference.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "aster/db/db.h"
#include "aster/vector/distance.h"

namespace aster {
namespace {

using Vec = std::vector<float>;

std::string FreshDir(const std::string& name) {
  const char* base = std::getenv("TEST_TMPDIR");
  std::string dir =
      std::string(base != nullptr ? base : "/tmp") + "/aster_vectors_" + name;
  (void)std::system(("rm -rf '" + dir + "'").c_str());
  return dir;
}

Vec RandomVector(std::mt19937& rng, uint32_t dim, Metric metric) {
  std::normal_distribution<float> normal;
  std::bernoulli_distribution bit(0.15);
  static const std::vector<Vec> centers = [] {
    std::mt19937 r(99);
    std::normal_distribution<float> d;
    std::vector<Vec> out(20, Vec(256));
    for (Vec& c : out) {
      for (float& x : c) x = 2.0f * d(r);
    }
    return out;
  }();
  const Vec& center = centers[rng() % centers.size()];
  Vec v(dim);
  for (uint32_t i = 0; i < dim; ++i) {
    v[i] = IsBitMetric(metric) ? ((center[i] > 1.0f) != bit(rng) ? 1.0f : 0.0f)
                               : center[i] + normal(rng);
  }
  return v;
}

std::vector<std::string> Ids(const std::vector<SearchHit>& hits) {
  std::vector<std::string> ids;
  for (const SearchHit& hit : hits) ids.push_back(hit.id);
  return ids;
}

std::string Key(int i) {
  char id[16];
  std::snprintf(id, sizeof(id), "doc-%05d", i);
  return id;
}

double Recall(const std::vector<SearchHit>& got,
              const std::vector<SearchHit>& want) {
  std::set<std::string> ids;
  for (const SearchHit& hit : want) ids.insert(hit.id);
  size_t found = 0;
  for (const SearchHit& hit : got) found += ids.count(hit.id);
  return want.empty() ? 1.0 : static_cast<double>(found) / want.size();
}

std::vector<SearchHit> BruteForce(const std::map<std::string, Vec>& docs,
                                  Metric metric, const Vec& query, size_t k) {
  std::vector<SearchHit> hits;
  for (const auto& [id, v] : docs)
    hits.push_back({id, Score(metric, query, v)});
  std::stable_sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
    return a.score > b.score;
  });
  if (hits.size() > k) hits.resize(k);
  return hits;
}

struct Kind {
  Metric metric;
  VectorEncoding encoding;
  IndexKind index;
};

class VectorKinds : public testing::TestWithParam<Kind> {};

TEST_P(VectorKinds, FindsWhatBruteForceFinds) {
  const auto [metric, encoding, index] = GetParam();
  constexpr uint32_t kDim = 70;  // not a multiple of any SIMD width or byte
  constexpr int kDocs = 1500;
  Db::Options options;
  options.dimension = kDim;
  options.metric = metric;
  options.vector_encoding = encoding;
  options.index = index;
  options.data_dir = FreshDir("kinds");
  options.wal_sync = SyncPolicy::kNever;
  options.idle_compaction_ms = 0;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  auto opened = Db::Open(options);
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  std::unique_ptr<Db> db = std::move(opened).value();

  std::mt19937 rng(7);
  std::map<std::string, Vec> docs;
  const auto put = [&](int i) {
    Row row;
    row.id = Key(i);
    row.timestamp = 1000 + static_cast<Timestamp>(docs.size());
    row.vector = RandomVector(rng, kDim, metric);
    docs[row.id] = row.vector;
    ASSERT_TRUE(db->Upsert(row).ok());
  };
  std::vector<Vec> queries;
  for (int i = 0; i < 25; ++i)
    queries.push_back(RandomVector(rng, kDim, metric));

  const bool lossy =
      encoding != VectorEncoding::kFloat32 && !IsBitMetric(metric);
  const auto check = [&](const std::string& when, bool exact,
                         uint32_t probes = 0) {
    double recall = 0.0;
    for (const Vec& q : queries) {
      SearchRequest request;
      request.vector = q;
      request.top_k = 10;
      request.ef_search = 200;
      request.probes = probes;
      auto got = db->TrySearch(request);
      ASSERT_TRUE(got.ok()) << got.status().message();
      const auto want = BruteForce(docs, metric, q, 10);
      ASSERT_EQ(got.value().size(), 10u) << when;
      if (exact) {
        for (size_t i = 0; i < 10; ++i) {
          EXPECT_NEAR(got.value()[i].score, want[i].score,
                      1e-3f * (1.0f + std::fabs(want[i].score)))
              << when;
        }
      }
      // Ties make ids ambiguous, scores not.
      size_t good = 0;
      for (const SearchHit& hit : got.value()) {
        good +=
            Score(metric, q, docs[hit.id]) >=
            want.back().score - 1e-3f * (1.0f + std::fabs(want.back().score));
      }
      recall += static_cast<double>(good) / 10.0 / queries.size();
    }
    const double least = encoding == VectorEncoding::kBinaryRabitq ? 0.3 : 0.9;
    EXPECT_GE(recall, least) << when;
  };

  for (int i = 0; i < kDocs; ++i) put(i);
  check("memtable", true);
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->BuildPendingIndexes().ok());
  check("segment", index == IndexKind::kFlat && !lossy);
  for (int i = kDocs - 100; i < kDocs + 400; ++i) put(i);
  ASSERT_TRUE(db->Flush().ok());
  check("two segments", false);
  // Reading every list is an exact search.
  if (index == IndexKind::kIvf) check("all lists", !lossy, 100000);
  ASSERT_TRUE(db->Compact().ok());
  EXPECT_EQ(db->segment_count(), 1u);
  check("compacted", index == IndexKind::kFlat && !lossy);
  db.reset();
  opened = Db::Open(options);
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  db = std::move(opened).value();
  EXPECT_EQ(db->segment_index_states()[0], SegState::kReady);
  check("reopened", index == IndexKind::kFlat && !lossy);

  const auto row = db->Get(Key(3));
  ASSERT_TRUE(row.has_value());
  if (!lossy) EXPECT_EQ(row->vector, docs[Key(3)]);
}

INSTANTIATE_TEST_SUITE_P(
    All, VectorKinds,
    testing::Values(
        Kind{Metric::kCosine, VectorEncoding::kFloat32, IndexKind::kIvf},
        Kind{Metric::kL2, VectorEncoding::kInt8Sq, IndexKind::kIvf},
        Kind{Metric::kCosine, VectorEncoding::kInt10, IndexKind::kIvf},
        Kind{Metric::kL2, VectorEncoding::kInt10, IndexKind::kHnsw},
        Kind{Metric::kL1, VectorEncoding::kInt10, IndexKind::kHnsw},
        Kind{Metric::kDot, VectorEncoding::kInt10, IndexKind::kFlat},
        Kind{Metric::kDot, VectorEncoding::kFloat16, IndexKind::kIvf},
        Kind{Metric::kL1, VectorEncoding::kFloat32, IndexKind::kIvf},
        Kind{Metric::kHamming, VectorEncoding::kFloat32, IndexKind::kIvf},
        Kind{Metric::kJaccard, VectorEncoding::kBits, IndexKind::kIvf},
        Kind{Metric::kL1, VectorEncoding::kFloat32, IndexKind::kHnsw},
        Kind{Metric::kL1, VectorEncoding::kInt8Sq, IndexKind::kHnsw},
        Kind{Metric::kL1, VectorEncoding::kFloat16, IndexKind::kFlat},
        Kind{Metric::kHamming, VectorEncoding::kFloat32, IndexKind::kHnsw},
        Kind{Metric::kJaccard, VectorEncoding::kFloat32, IndexKind::kHnsw},
        Kind{Metric::kHamming, VectorEncoding::kBits, IndexKind::kFlat},
        Kind{Metric::kJaccard, VectorEncoding::kBits, IndexKind::kFlat},
        Kind{Metric::kCosine, VectorEncoding::kInt8Sq, IndexKind::kFlat},
        Kind{Metric::kCosine, VectorEncoding::kBinaryRabitq, IndexKind::kIvf}));

// ---------------------------------------------------------------------------

Db::Options NamedOptions(const std::string& dir) {
  Db::Options options;
  VectorField title{
      .name = "title", .dimension = 24, .metric = Metric::kCosine};
  VectorField image{.name = "image",
                    .dimension = 33,
                    .metric = Metric::kL2,
                    .encoding = VectorEncoding::kInt8Sq,
                    .index = IndexKind::kIvf};
  VectorField hash{.name = "hash", .dimension = 45, .metric = Metric::kHamming};
  options.vectors = {title, image, hash};
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;
  options.idle_compaction_ms = 0;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  return options;
}

class NamedVectorsTest : public testing::Test {
 protected:
  void Open(const std::string& name) {
    options_ = NamedOptions(name.empty() ? "" : FreshDir(name));
    Reopen();
  }
  void Reopen() {
    db_.reset();
    if (options_.data_dir.empty()) {
      db_ = std::make_unique<Db>(options_);
      return;
    }
    auto opened = Db::Open(options_);
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    db_ = std::move(opened).value();
  }
  Vec Random(size_t field) {
    const VectorField& f = options_.vectors[field];
    return RandomVector(rng_, f.dimension, f.metric);
  }
  void Put(int i) {
    NamedVectors vectors;
    // Every third row lacks the image, every fifth the title.
    if (i % 5 != 0) vectors["title"] = Random(0);
    if (i % 3 != 0) vectors["image"] = Random(1);
    if (i % 7 != 0 || vectors.empty()) vectors["hash"] = Random(2);
    Row row;
    row.id = Key(i);
    row.timestamp = ++clock_;
    if (i % 2 == 0) row.tags = {"even"};
    ASSERT_TRUE(db_->JoinVectors(vectors, &row).ok());
    ASSERT_TRUE(db_->Upsert(row).ok());
    docs_[row.id] = vectors;
  }
  void Delete(int i) {
    ASSERT_TRUE(db_->Delete(Key(i), ++clock_).ok());
    docs_.erase(Key(i));
  }
  std::map<std::string, Vec> FieldDocs(const std::string& field) const {
    std::map<std::string, Vec> out;
    for (const auto& [id, vectors] : docs_) {
      if (const auto it = vectors.find(field); it != vectors.end()) {
        out[id] = it->second;
      }
    }
    return out;
  }

  void Check(const std::string& when) {
    double recall[3] = {0, 0, 0};
    double fused = 0;
    constexpr int kQueries = 20;
    for (int q = 0; q < kQueries; ++q) {
      const Vec queries[3] = {Random(0), Random(1), Random(2)};
      for (size_t f = 0; f < 3; ++f) {
        SearchRequest request;
        request.fields = {{options_.vectors[f].name, queries[f]}};
        request.probes = 20;
        auto got = db_->TrySearch(request);
        ASSERT_TRUE(got.ok()) << got.status().message();
        ASSERT_EQ(got.value().size(), 10u) << when;
        EXPECT_TRUE(got.value()[0].field_scores.empty());
        const auto docs = FieldDocs(options_.vectors[f].name);
        for (const SearchHit& hit : got.value()) {
          ASSERT_TRUE(docs.count(hit.id)) << when << ' ' << hit.id;
        }
        const Metric metric = options_.vectors[f].metric;
        const float last =
            BruteForce(docs, metric, queries[f], 10).back().score;
        for (const SearchHit& hit : got.value()) {
          recall[f] += Score(metric, queries[f], docs.at(hit.id)) >=
                       last - 0.05f * std::fabs(last);
        }
      }

      // Weighted scores, against scoring every row.
      SearchRequest request;
      request.fields = {{"title", queries[0], 2.0f},
                        {"image", queries[1], 1.0f},
                        {"hash", queries[2], 1.0f}};
      request.fusion = Fusion::kScore;
      request.probes = 20;
      std::vector<SearchHit> want;
      for (const auto& [id, vectors] : docs_) {
        float sum = 0;
        for (size_t f = 0; f < 3; ++f) {
          const VectorField& field = options_.vectors[f];
          const auto it = vectors.find(field.name);
          if (it == vectors.end()) continue;
          sum += request.fields[f].weight / 4.0f *
                 NormalizedScore(field.metric,
                                 Score(field.metric, queries[f], it->second),
                                 field.dimension);
        }
        want.push_back({id, sum});
      }
      std::sort(want.begin(), want.end(),
                [](const auto& a, const auto& b) { return a.score > b.score; });
      want.resize(10);
      auto got = db_->TrySearch(request);
      ASSERT_TRUE(got.ok());
      ASSERT_EQ(got.value().size(), 10u);
      fused += Recall(got.value(), want);
      for (const SearchHit& hit : got.value()) {
        const NamedVectors& vectors = docs_.at(hit.id);
        ASSERT_EQ(hit.field_scores.size(), vectors.size());
        size_t scored = 0;
        for (size_t f = 0; f < 3; ++f) {
          const auto it = vectors.find(options_.vectors[f].name);
          if (it == vectors.end()) continue;
          const FieldScore& got_score = hit.field_scores[scored++];
          ASSERT_EQ(got_score.field, it->first);
          const float s =
              Score(options_.vectors[f].metric, queries[f], it->second);
          EXPECT_NEAR(got_score.score, s, 0.05f * (1 + std::fabs(s)));
        }
      }
    }
    for (double r : recall) EXPECT_GE(r / (10 * kQueries), 0.95) << when;
    EXPECT_GE(fused / kQueries, 0.85) << when;
  }

  void Lifecycle() {
    for (int i = 0; i < 1200; ++i) Put(i);
    Check("memtable");
    ASSERT_TRUE(db_->Flush().ok());
    ASSERT_TRUE(db_->BuildPendingIndexes().ok());
    Check("segment");
    for (int i = 1100; i < 1600; ++i) Put(i);
    for (int i = 0; i < 100; ++i) Delete(i * 11);
    Check("segment and memtable");
    ASSERT_TRUE(db_->Flush().ok());
    ASSERT_TRUE(db_->Compact().ok());
    EXPECT_EQ(db_->segment_count(), 1u);
    Check("compacted");
  }

  void CheckContents() {
    for (int i = 0; i < 1600; ++i) {
      const auto row = db_->Get(Key(i));
      const auto it = docs_.find(Key(i));
      ASSERT_EQ(row.has_value(), it != docs_.end());
      if (!row) continue;
      const NamedVectors vectors = db_->SplitVectors(*row);
      ASSERT_EQ(vectors.size(), it->second.size());
      for (const auto& [name, v] : it->second) {
        ASSERT_TRUE(vectors.count(name));
        for (size_t d = 0; d < v.size(); ++d) {
          ASSERT_NEAR(vectors.at(name)[d], v[d], name == "image" ? 0.1 : 0.0);
        }
      }
    }
  }

  Db::Options options_;
  std::unique_ptr<Db> db_;
  std::mt19937 rng_{11};
  Timestamp clock_ = 1000;
  std::map<std::string, NamedVectors> docs_;
};

TEST_F(NamedVectorsTest, DurableLifecycle) {
  Open("named");
  Lifecycle();
  CheckContents();
  Reopen();
  EXPECT_EQ(db_->segment_index_states()[0], SegState::kReady);
  Check("reopened");
  CheckContents();
}

TEST_F(NamedVectorsTest, InMemoryLifecycle) {
  Open("");
  Lifecycle();
  CheckContents();
}

TEST_F(NamedVectorsTest, RecoversFromTheLog) {
  Open("named_wal");
  for (int i = 0; i < 300; ++i) Put(i);
  Reopen();
  Check("replayed");
}

TEST_F(NamedVectorsTest, ExtendsGraphsWhenCompacting) {
  options_ = NamedOptions(FreshDir("named_extend"));
  options_.hnsw_compaction_insert_into_largest = true;
  Reopen();
  Lifecycle();
}

TEST_F(NamedVectorsTest, LastRowsWithoutAField) {
  Open("named_last");
  const auto put = [&](const char* id, const char* field, size_t dim) {
    Row row;
    row.id = id;
    row.timestamp = ++clock_;
    ASSERT_TRUE(db_->JoinVectors({{field, Vec(dim, 1.0f)}}, &row).ok());
    ASSERT_TRUE(db_->Upsert(row).ok());
  };
  put("1", "title", 24);
  put("2", "image", 33);
  ASSERT_TRUE(db_->Flush().ok());
  put("3", "title", 24);
  put("4", "hash", 45);
  ASSERT_TRUE(db_->Flush().ok());
  auto built = db_->BuildPendingIndexes();
  ASSERT_TRUE(built.ok()) << built.message();
  auto merged = db_->Compact();
  ASSERT_TRUE(merged.ok()) << merged.message();
  SearchRequest request;
  request.fields = {{"title", Vec(24, 1.0f)}};
  EXPECT_EQ(db_->Search(request).size(), 2u);
}

TEST_F(NamedVectorsTest, OnlyTombstonesSurviveAFlush) {
  Open("named_tombstones");
  for (int i = 0; i < 5; ++i) Delete(i);
  ASSERT_TRUE(db_->Flush().ok());
  for (int i = 0; i < 50; ++i) Put(i);
  ASSERT_TRUE(db_->Flush().ok());
  Reopen();
  ASSERT_TRUE(db_->Compact().ok());
  Check("after tombstones");
}

TEST_F(NamedVectorsTest, RankFusionPrefersRowsGoodInBoth) {
  Open("");
  const auto unit = [](size_t dim, size_t at, float x) {
    Vec v(dim);
    v[at] = 1.0f;
    v[at + 1] = x;
    return v;
  };
  const auto put = [&](const char* id, float title,
                       std::optional<float> image) {
    NamedVectors vectors{{"title", unit(24, 0, title)}};
    if (image) vectors["image"] = unit(33, 0, *image);
    Row row;
    row.id = id;
    row.timestamp = 1;
    ASSERT_TRUE(db_->JoinVectors(vectors, &row).ok());
    ASSERT_TRUE(db_->Upsert(row).ok());
  };
  put("both", 0.2f, 0.2f);
  put("title", 0.1f, 5.0f);
  put("image", 5.0f, 0.1f);
  put("no-image", 0.3f, std::nullopt);
  SearchRequest request;
  request.fields = {{"title", unit(24, 0, 0)}, {"image", unit(33, 0, 0)}};
  auto hits = db_->TrySearch(request);
  ASSERT_TRUE(hits.ok());
  // Ranks: title t1 b2 n3 i4; image i1 b2 t3.
  EXPECT_EQ(Ids(hits.value()),
            (std::vector<std::string>{"title", "both", "image", "no-image"}));
  EXPECT_NEAR(hits.value()[1].score, 2.0 / 62, 1e-6);
  EXPECT_NEAR(hits.value()[3].score, 1.0 / 63, 1e-6);
  request.fields[1].weight = 0.0f;
  hits = db_->TrySearch(request);
  EXPECT_EQ(hits.value().back().id, "image");
}

TEST_F(NamedVectorsTest, LikeOffsetAndMinScore) {
  Open("named_like");
  for (int i = 0; i < 400; ++i) Put(i);
  for (const bool flushed : {false, true}) {
    if (flushed) {
      ASSERT_TRUE(db_->Flush().ok());
      ASSERT_TRUE(db_->BuildPendingIndexes().ok());
    }
    SearchRequest request;
    request.like = Key(1);  // has all three
    request.probes = 100;
    auto hits = db_->TrySearch(request);
    ASSERT_TRUE(hits.ok());
    ASSERT_EQ(hits.value().size(), 10u);
    EXPECT_FALSE(hits.value()[0].field_scores.empty());
    for (const SearchHit& hit : hits.value()) EXPECT_NE(hit.id, Key(1));

    // Paging gives the same list in pieces.
    request.fields = {{"title", {}}};
    request.top_k = 20;
    const auto all = db_->TrySearch(request);
    request.top_k = 5;
    std::vector<std::string> pages;
    for (request.offset = 0; request.offset < 20; request.offset += 5) {
      const auto page = db_->TrySearch(request);
      for (const auto& id : Ids(page.value())) pages.push_back(id);
    }
    EXPECT_EQ(pages, Ids(all.value()));

    // The same as searching for the vector itself.
    SearchRequest direct;
    direct.fields = {{"title", docs_[Key(1)]["title"]}};
    direct.top_k = 21;
    auto expected = Ids(db_->Search(direct));
    expected.erase(std::find(expected.begin(), expected.end(), Key(1)));
    EXPECT_EQ(Ids(all.value()), expected);

    request.offset = 0;
    request.top_k = 20;
    request.min_score = all.value()[7].score;
    EXPECT_EQ(db_->Search(request).size(), 8u);

    request = {};
    request.like = "nobody";
    EXPECT_EQ(db_->TrySearch(request).status().code(), StatusCode::kNotFound);
    request.like = Key(5);  // has no title
    request.fields = {{"title", {}}};
    EXPECT_EQ(db_->TrySearch(request).status().code(),
              StatusCode::kInvalidArgument);
  }
}

TEST_F(NamedVectorsTest, TagsFilterEveryField) {
  Open("");
  for (int i = 0; i < 300; ++i) Put(i);
  ASSERT_TRUE(db_->Flush().ok());
  SearchRequest request;
  request.fields = {{"title", Random(0)}, {"hash", Random(2)}};
  request.tags = {"even"};
  const auto hits = db_->Search(request);
  ASSERT_EQ(hits.size(), 10u);
  for (const SearchHit& hit : hits) {
    EXPECT_EQ((hit.id.back() - '0') % 2, 0) << hit.id;
  }
}

TEST_F(NamedVectorsTest, RefusesWhatDoesNotFit) {
  Open("");
  Row row;
  row.id = "x";
  EXPECT_FALSE(db_->JoinVectors({}, &row).ok());
  EXPECT_FALSE(db_->JoinVectors({{"title", Vec(23)}}, &row).ok());
  EXPECT_FALSE(db_->JoinVectors({{"other", Vec(24)}}, &row).ok());
  EXPECT_FALSE(db_->JoinVectors({{"hash", Vec(45, 0.5f)}}, &row).ok());
  row.vector = Vec(102, std::nanf(""));
  EXPECT_FALSE(db_->Upsert(row).ok());
  row.vector = Vec(24);
  EXPECT_FALSE(db_->Upsert(row).ok());

  const auto refused = [&](const SearchRequest& request) {
    return db_->TrySearch(request).status().code() ==
           StatusCode::kInvalidArgument;
  };
  EXPECT_TRUE(refused({}));
  EXPECT_TRUE(refused({.vector = Vec(24)}));
  EXPECT_TRUE(refused({.fields = {{"title", Vec(3)}}}));
  EXPECT_TRUE(refused({.fields = {{"nope", Vec(3)}}}));
  EXPECT_TRUE(refused({.fields = {{"title", Vec(24)}, {"title", Vec(24)}}}));
  EXPECT_TRUE(refused({.fields = {{"title", Vec(24), -1.0f}}}));
}

TEST_F(NamedVectorsTest, DamagedFilesNeverCrash) {
  Open("named_damage");
  for (int i = 0; i < 60; ++i) Put(i);
  ASSERT_TRUE(db_->Flush().ok());
  ASSERT_TRUE(db_->BuildPendingIndexes().ok());
  for (int i = 60; i < 70; ++i) Put(i);
  db_.reset();

  const std::filesystem::path good = options_.data_dir;
  std::vector<std::filesystem::path> files;
  for (const auto& f : std::filesystem::recursive_directory_iterator(good)) {
    if (f.is_regular_file() && f.file_size() > 0) files.push_back(f.path());
  }
  ASSERT_GE(files.size(), 5u);
  options_.data_dir = FreshDir("named_damaged");
  size_t opened = 0;
  for (int round = 0; round < 400; ++round) {
    std::filesystem::remove_all(options_.data_dir);
    std::filesystem::copy(good, options_.data_dir,
                          std::filesystem::copy_options::recursive);
    const auto file =
        std::filesystem::path(options_.data_dir) /
        std::filesystem::relative(files[rng_() % files.size()], good);
    const auto size = std::filesystem::file_size(file);
    if (round % 4 == 0) {
      std::filesystem::resize_file(file, rng_() % size);
    } else {
      std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
      f.seekp(static_cast<std::streamoff>(rng_() % size));
      const char byte = static_cast<char>(rng_());
      f.write(&byte, 1);
    }
    auto db = Db::Open(options_);
    if (!db.ok()) continue;
    ++opened;
    SearchRequest request;
    request.fields = {{"title", Random(0)}, {"image", Random(1)}};
    (void)db.value()->TrySearch(request);
    (void)db.value()->Get(Key(3));
    (void)db.value()->Compact();
  }
  EXPECT_GT(opened, 0u);
}

TEST(VectorOptions, Validated) {
  Db::Options options;
  options.data_dir = FreshDir("options");
  options.vectors = {{.name = "a", .dimension = 3},
                     {.name = "a", .dimension = 3}};
  EXPECT_FALSE(Db::Open(options).ok());
  options.vectors = {{.name = "a", .dimension = 0}};
  EXPECT_FALSE(Db::Open(options).ok());
  options.vectors = {{.name = "a", .dimension = 9000},
                     {.name = "b", .dimension = 9000}};
  EXPECT_FALSE(Db::Open(options).ok());
  options.vectors = {{.name = "a",
                      .dimension = 3,
                      .metric = Metric::kHamming,
                      .encoding = VectorEncoding::kInt8Sq}};
  EXPECT_FALSE(Db::Open(options).ok());
  options.vectors.clear();
  options.dimension = 3;
  options.vector_encoding = VectorEncoding::kBits;
  EXPECT_FALSE(Db::Open(options).ok());
}

Row PlainRow(const std::string& id, Vec vector) {
  static Timestamp clock = 0;
  Row row;
  row.id = id;
  row.vector = std::move(vector);
  row.timestamp = ++clock;
  return row;
}

TEST(VectorOptions, DurableRowsHaveOneSize) {
  Db::Options options;  // no dimension
  options.data_dir = FreshDir("one_size");
  {
    auto db = std::move(Db::Open(options)).value();
    EXPECT_FALSE(db->Upsert(PlainRow("none", {})).ok());
    ASSERT_TRUE(db->Upsert(PlainRow("a", Vec(4, 1.0f))).ok());
    ASSERT_TRUE(db->Flush().ok());
    EXPECT_FALSE(db->Upsert(PlainRow("b", Vec(8, 1.0f))).ok());
    ASSERT_TRUE(db->Upsert(PlainRow("c", Vec(4, 1.0f))).ok());
  }
  for (const uint32_t dimension : {8u, 0u}) {
    options.dimension = dimension;
    auto db = Db::Open(options);
    ASSERT_EQ(db.ok(), dimension == 0);
    if (!db.ok()) continue;
    EXPECT_FALSE(db.value()->Upsert(PlainRow("b", Vec(8, 1.0f))).ok());
    ASSERT_TRUE(db.value()->Flush().ok());
    ASSERT_TRUE(db.value()->Compact().ok());
  }
  auto db = Db::Open(options);
  ASSERT_TRUE(db.ok()) << db.status().message();
  EXPECT_TRUE(db.value()->Get("a").has_value());
  EXPECT_TRUE(db.value()->Get("c").has_value());
}

TEST(VectorOptions, LogOfOtherVectorsIsRefused) {
  Db::Options options;
  options.dimension = 4;
  options.data_dir = FreshDir("other_log");
  {
    auto db = std::move(Db::Open(options)).value();
    ASSERT_TRUE(db->Upsert(PlainRow("a", Vec(4, 1.0f))).ok());
  }
  options.dimension = 0;
  options.vectors = {{.name = "t", .dimension = 24}};
  EXPECT_FALSE(Db::Open(options).ok());
}

TEST(VectorOptions, MixedSizesInMemory) {
  Db db{Db::Options{}};
  ASSERT_TRUE(db.Upsert(PlainRow("a", {})).ok());
  ASSERT_TRUE(db.Upsert(PlainRow("b", Vec(4, 1.0f))).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Upsert(PlainRow("c", Vec(3, 1.0f))).ok());
  ASSERT_TRUE(db.Flush().ok());
  EXPECT_TRUE(db.Compact().ok());
}

TEST(VectorOptions, ValuesThatCannotBeScoredAreRefused) {
  for (const VectorEncoding encoding :
       {VectorEncoding::kFloat32, VectorEncoding::kFloat16}) {
    Db::Options options;
    options.dimension = 2;
    options.vector_encoding = encoding;
    Db db{options};
    EXPECT_FALSE(db.Upsert(PlainRow("a", {1e20f, 1.0f})).ok());
    EXPECT_EQ(db.Upsert(PlainRow("b", {65510.0f, 1.0f})).ok(),
              encoding == VectorEncoding::kFloat32);
    EXPECT_TRUE(db.Upsert(PlainRow("c", {-65504.0f, 1.0f})).ok());
    ASSERT_TRUE(db.Flush().ok());
    EXPECT_EQ(db.Get("c")->vector[0], -65504.0f);
  }
}

TEST(VectorOptions, OtherFieldsThanStoredAreRefused) {
  Db::Options options = NamedOptions(FreshDir("changed"));
  {
    auto db = std::move(Db::Open(options)).value();
    Row row;
    row.id = "x";
    row.timestamp = 1;
    ASSERT_TRUE(db->JoinVectors({{"title", Vec(24, 1.0f)}}, &row).ok());
    ASSERT_TRUE(db->Upsert(row).ok());
    ASSERT_TRUE(db->Flush().ok());
  }
  options.vectors.pop_back();
  EXPECT_FALSE(Db::Open(options).ok());
}

}  // namespace
}  // namespace aster
