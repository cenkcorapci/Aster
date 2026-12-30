#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "aster/core/crc32.h"
#include "aster/index/bloom.h"
#include "aster/index/vector_index.h"
#include "aster/vector/distance.h"
#include "aster/vector/vector_encoding.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_build.h"
#include "aster/index/hnsw_search.h"
#include "aster/index/hnsw_search_layer.h"
#endif

namespace aster {
namespace {

TEST(Distance, Kernels) {
  const std::vector<float> a = {1.0f, 0.0f, 0.0f};
  const std::vector<float> b = {0.0f, 1.0f, 0.0f};
  EXPECT_FLOAT_EQ(L2Squared(a, a), 0.0f);
  EXPECT_FLOAT_EQ(L2Squared(a, b), 2.0f);
  EXPECT_FLOAT_EQ(Dot(a, b), 0.0f);
  EXPECT_FLOAT_EQ(Dot(a, a), 1.0f);
  EXPECT_FLOAT_EQ(CosineSimilarity(a, a), 1.0f);
  EXPECT_FLOAT_EQ(CosineSimilarity(a, b), 0.0f);
}

TEST(Distance, ZeroVectorCosineIsZero) {
  const std::vector<float> z = {0.0f, 0.0f};
  const std::vector<float> a = {1.0f, 0.0f};
  EXPECT_FLOAT_EQ(CosineSimilarity(z, a), 0.0f);
  EXPECT_FLOAT_EQ(CosineSimilarity(z, z), 0.0f);
}

TEST(Distance, ScoreIsHigherIsBetterForAllMetrics) {
  const std::vector<float> q = {1.0f, 0.0f};
  const std::vector<float> near = {0.9f, 0.1f};
  const std::vector<float> far = {-1.0f, 0.0f};
  for (Metric m : {Metric::kL2, Metric::kDot, Metric::kCosine}) {
    EXPECT_GT(Score(m, q, near), Score(m, q, far));
  }
}

TEST(Distance, ScoreMatchesMetricDefinition) {
  const std::vector<float> a = {1.0f, 2.0f};
  const std::vector<float> b = {3.0f, 4.0f};
  EXPECT_FLOAT_EQ(Score(Metric::kL2, a, b), -L2Squared(a, b));
  EXPECT_FLOAT_EQ(Score(Metric::kDot, a, b), Dot(a, b));
  EXPECT_FLOAT_EQ(Score(Metric::kCosine, a, b), CosineSimilarity(a, b));
}

TEST(ExactIndex, ReturnsNearestNeighborsInScoreOrder) {
  std::vector<std::vector<float>> data = {
      {1.0f, 0.0f}, {0.0f, 1.0f}, {0.9f, 0.1f}, {-1.0f, 0.0f}};
  std::vector<IndexEntry> entries;
  for (size_t i = 0; i < data.size(); ++i) {
    entries.push_back({"row-" + std::to_string(i), data[i]});
  }
  auto index = BuildExactIndex(Metric::kL2, std::move(entries));
  ASSERT_EQ(index->size(), 4u);

  const std::vector<float> query = {1.0f, 0.0f};
  auto hits = index->Search(query, 2, /*ef_search=*/0);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "row-0");
  EXPECT_EQ(hits[1].id, "row-2");
  EXPECT_GE(hits[0].score, hits[1].score);
}

TEST(ExactIndex, PackedInt8ScoresMatchIndividualScoring) {
  constexpr uint32_t dim = 9;
  const std::vector<float> vectors = {1,  2,  3,  4,  5,  6,  7,  8,  9,
                                      -1, -2, -3, -4, -5, -6, -7, -8, -9,
                                      2,  3,  4,  5,  6,  7,  8,  9,  10};
  auto encoded = CompactVectorStore::Encode(VectorEncoding::kInt8Sq, dim,
                                            vectors.data(), 3);
  ASSERT_TRUE(encoded.ok());
  auto packed =
      std::make_shared<CompactVectorStore>(std::move(encoded.value()));
  std::vector<Row> four(4);
  four[0].id = "two";
  four[1].tombstone = true;
  four[2].id = "zero";
  four[3].id = "one";
  auto rows = RowTable::FromRows(std::move(four)).value();
  auto slots = std::make_shared<std::vector<uint32_t>>(
      std::initializer_list<uint32_t>{2, 0xFFFFFFFFu, 0, 1});
  auto index = BuildExactIndex(Metric::kL2, rows, packed, slots);
  const std::vector<float> query = {1, 2, 3, 4, 5, 6, 7, 8, 9};
  auto hits = index->Search(query, 3, 0);
  ASSERT_EQ(hits.size(), 3u);
  EXPECT_EQ(hits[0].id, "zero");
  EXPECT_EQ(hits[1].id, "two");
  EXPECT_EQ(hits[2].id, "one");
  for (const auto& hit : hits) {
    const size_t slot = hit.id == "zero" ? 0 : (hit.id == "one" ? 1 : 2);
    const float reference = ScorePacked(Metric::kL2, VectorEncoding::kInt8Sq,
                                        dim, query, packed->PackedAt(slot));
    // Search scores come from the float int8 kernel. ScorePacked sums the
    // same L2 in double, so Linux builds differ by a few float ULPs.
    EXPECT_NEAR(hit.score, reference,
                1e-5f * std::max(1.0f, std::fabs(reference)));
  }
}

// Scans of this size are split across threads.
TEST(ExactIndex, LargeScansFindWhatASortFinds) {
  constexpr uint32_t kRows = 40000, kDimension = 64;  // 10 MB of floats
  std::mt19937 rng(3);
  std::normal_distribution<float> normal;
  std::vector<Row> rows(kRows);
  std::vector<float> all;
  for (uint32_t i = 0; i < kRows; ++i) {
    rows[i].id = std::to_string(1000000 + i);
    // Some equal vectors, so that ties cross the borders of the parts.
    for (uint32_t d = 0; d < kDimension; ++d) {
      all.push_back(i % 5000 == 4999 ? 0.25f : normal(rng));
    }
  }
  auto table = RowTable::FromRows(std::move(rows));
  ASSERT_TRUE(table.ok()) << table.status().message();
  auto store = CompactVectorStore::Encode(VectorEncoding::kFloat32, kDimension,
                                          all.data(), kRows);
  ASSERT_TRUE(store.ok());
  auto slots = std::make_shared<std::vector<uint32_t>>(kRows);
  std::iota(slots->begin(), slots->end(), 0u);
  const auto index = BuildExactIndex(
      Metric::kL2, table.value(),
      std::make_shared<CompactVectorStore>(std::move(store).value()), slots);
  ASSERT_NE(index, nullptr);
  for (int q = 0; q < 5; ++q) {
    std::vector<float> query(kDimension, 0.25f);
    if (q > 0) {
      for (float& x : query) x = normal(rng);
    }
    std::vector<std::pair<float, uint32_t>> expected;
    for (uint32_t i = 0; i < kRows; ++i) {
      expected.push_back(
          {-Score(Metric::kL2, query,
                  VectorView(all.data() + size_t{i} * kDimension, kDimension)),
           i});
    }
    std::partial_sort(expected.begin(), expected.begin() + 20, expected.end());
    const auto hits = index->Search(query, 20, 0);
    ASSERT_EQ(hits.size(), 20u);
    for (size_t i = 0; i < hits.size(); ++i) {
      EXPECT_NEAR(hits[i].score, -expected[i].first,
                  1e-4f * std::abs(expected[i].first) + 1e-6f);
      EXPECT_EQ(hits[i].id, std::to_string(1000000 + expected[i].second)) << i;
    }
  }
}

TEST(ExactIndex, JointScansKeepRowsAtTheCut) {
  std::vector<Row> rows(6);
  std::vector<float> all;
  for (int i = 0; i < 6; ++i) {
    rows[i].id = std::to_string(i);
    // Scores 0, -1, -1, -4, -4, -9.
    rows[i].vector = {std::vector<float>{0, 1, 1, 2, 2, 3}[i], 0.0f};
    all.insert(all.end(), rows[i].vector.begin(), rows[i].vector.end());
  }
  const std::shared_ptr<const RowTable> table =
      RowTable::FromRows(std::move(rows)).value();
  const auto store = std::make_shared<CompactVectorStore>(
      CompactVectorStore::Encode(VectorEncoding::kFloat32, 2, all.data(), 6)
          .value());
  const auto slots = std::make_shared<std::vector<uint32_t>>(6);
  std::iota(slots->begin(), slots->end(), 0u);
  const std::vector<float> query = {0.0f, 0.0f};
  const std::vector<uint32_t> ordinals = {0, 1, 2, 3, 4, 5};
  const auto floats = BuildExactIndex(Metric::kL2, table);
  const auto codes = BuildExactIndex(Metric::kL2, table, store, slots);
  using Scan = std::function<std::vector<RowHit>(const JointScan&)>;
  for (const Scan& scan : std::vector<Scan>{
           [&](const JointScan& joint) {
             return floats->SearchRows(query, 100, 0, nullptr, &joint);
           },
           [&](const JointScan& joint) {
             return codes->SearchRows(query, 100, 0, nullptr, &joint);
           },
           [&](const JointScan& joint) {
             return ExactSearchOrdinals(Metric::kL2, *table, nullptr, nullptr,
                                        ordinals, query, 100, nullptr, &joint);
           },
           [&](const JointScan& joint) {
             return ExactSearchOrdinals(Metric::kL2, *table, store.get(),
                                        slots.get(), ordinals, query, 100,
                                        nullptr, &joint);
           }}) {
    const auto found = [&](const JointScan& joint) {
      std::vector<uint32_t> out;
      for (const RowHit& hit : scan(joint)) out.push_back(hit.ordinal);
      return out;
    };
    SharedCut cut;
    cut.Raise(-4.0f);
    cut.Raise(-5.0f);  // changes nothing
    EXPECT_EQ(found({10, {}, &cut}), (std::vector<uint32_t>{0, 1, 2, 3, 4}));
    EXPECT_EQ(cut.value(), -4.0f);  // there are no 10 rows
    // A row that does not count does not raise the cut either.
    EXPECT_EQ(found({2, [](uint32_t row) { return row != 1; }, &cut}),
              (std::vector<uint32_t>{0, 2}));
    EXPECT_EQ(cut.value(), -1.0f);
  }
}

TEST(ExactIndex, TopKLargerThanIndex) {
  const std::vector<float> v = {1.0f};
  std::vector<IndexEntry> entries = {{"only", v}};
  auto index = BuildExactIndex(Metric::kCosine, std::move(entries));
  auto hits = index->Search(v, 10, 0);
  EXPECT_EQ(hits.size(), 1u);
}

TEST(ExactIndex, EmptyIndex) {
  auto index = BuildExactIndex(Metric::kDot, std::vector<IndexEntry>{});
  EXPECT_EQ(index->size(), 0u);
  const std::vector<float> q = {1.0f};
  EXPECT_TRUE(index->Search(q, 5, 0).empty());
}

TEST(ExactIndex, DotProductOrdering) {
  const std::vector<float> a = {1.0f, 0.0f};
  const std::vector<float> b = {0.5f, 0.0f};
  const std::vector<float> c = {-1.0f, 0.0f};
  std::vector<IndexEntry> entries = {{"a", a}, {"b", b}, {"c", c}};
  auto index = BuildExactIndex(Metric::kDot, std::move(entries));
  const std::vector<float> q = {1.0f, 0.0f};
  auto hits = index->Search(q, 3, 0);
  ASSERT_EQ(hits.size(), 3u);
  EXPECT_EQ(hits[0].id, "a");
  EXPECT_EQ(hits[1].id, "b");
  EXPECT_EQ(hits[2].id, "c");
}

TEST(Bloom, NegativesAreExcluded) {
  BloomFilter bloom = BloomFilter::Build({"a", "b", "c"});
  EXPECT_TRUE(bloom.MayContain("a"));
  EXPECT_TRUE(bloom.MayContain("b"));
  EXPECT_FALSE(bloom.MayContain("definitely-missing-key-xyz"));
}

TEST(Bloom, EmptyKeySetStillConstructs) {
  BloomFilter bloom = BloomFilter::Build({});
  EXPECT_GT(bloom.num_bits(), 0u);
  EXPECT_GT(bloom.num_hashes(), 0u);
}

TEST(Bloom, RoundTripFromBits) {
  BloomFilter built = BloomFilter::Build({"alpha", "beta"});
  auto copy = BloomFilter::FromBits(built.num_bits(), built.num_hashes(),
                                    built.seed(), built.bits());
  EXPECT_TRUE(copy.MayContain("alpha"));
  EXPECT_TRUE(copy.MayContain("beta"));
  EXPECT_FALSE(copy.MayContain("gamma-not-present-zzzz"));
}

TEST(Bloom, ZeroBitsAlwaysMaybeContains) {
  BloomFilter empty(0, 0, 0);
  EXPECT_TRUE(empty.MayContain("anything"));
  empty.Add("x");  // no-op
  EXPECT_TRUE(empty.MayContain("x"));
}

#if ASTER_ENABLE_HNSW
TEST(HnswParams, DefaultsPresentWhenEnabled) {
  HnswParams p;
  EXPECT_EQ(p.m, 16u);
  EXPECT_EQ(p.ef_construction, 128u);
  EXPECT_EQ(p.ef_search_default, 64u);
  EXPECT_EQ(p.max_layers, 16u);
  EXPECT_EQ(HnswLayer0MaxDegree(p), 32u);
}

HnswGraph MakeFixtureGraph() {
  HnswParams params;
  params.m = 4;
  params.ef_construction = 32;
  params.ef_search_default = 16;
  params.max_layers = 8;

  HnswGraph g(params);
  g.set_segment_id(42);

  // Tiny hand-built hierarchy (no insert heuristic):
  //   layer 2: 0
  //   layer 1: 0 — 2
  //   layer 0: 0 — 1 — 2 — 3
  EXPECT_TRUE(g.AddNode(/*row_ordinal=*/10, /*level=*/2).ok());
  EXPECT_TRUE(g.AddNode(/*row_ordinal=*/11, /*level=*/0).ok());
  EXPECT_TRUE(g.AddNode(/*row_ordinal=*/12, /*level=*/1).ok());
  EXPECT_TRUE(g.AddNode(/*row_ordinal=*/13, /*level=*/0).ok());

  EXPECT_EQ(g.entry_point(), 0u);
  EXPECT_EQ(g.max_level(), 2u);
  EXPECT_TRUE(g.SetNeighbors(0, 0, {1, 2}).ok());
  EXPECT_TRUE(g.SetNeighbors(1, 0, {0, 2}).ok());
  EXPECT_TRUE(g.SetNeighbors(2, 0, {0, 1, 3}).ok());
  EXPECT_TRUE(g.SetNeighbors(3, 0, {2}).ok());
  EXPECT_TRUE(g.SetNeighbors(0, 1, {2}).ok());
  EXPECT_TRUE(g.SetNeighbors(2, 1, {0}).ok());
  EXPECT_TRUE(g.SetNeighbors(0, 2, {}).ok());
  return g;
}

TEST(HnswGraph, SerializeLoadRoundTripBytes) {
  const HnswGraph g = MakeFixtureGraph();
  const std::string bytes = g.Serialize();
  ASSERT_GE(bytes.size(), static_cast<size_t>(HnswGraph::kHeaderBytes +
                                              HnswGraph::kFooterBytes));

  auto loaded = HnswGraph::Load(bytes);
  ASSERT_TRUE(loaded.ok()) << loaded.status().message();
  EXPECT_EQ(loaded.value(), g);
  EXPECT_EQ(loaded.value().segment_id(), 42u);
  EXPECT_EQ(loaded.value().RowOrdinal(2), 12u);
  EXPECT_EQ(loaded.value().Neighbors(2, 0), (std::vector<uint32_t>{0, 1, 3}));
}

TEST(HnswGraph, SerializeLoadRoundTripFile) {
  const HnswGraph g = MakeFixtureGraph();
  const std::string path = "aster_hnsw_roundtrip_test.hnsw";
  ASSERT_TRUE(g.WriteToFile(path).ok());

  auto loaded = HnswGraph::LoadFromFile(path);
  std::remove(path.c_str());
  ASSERT_TRUE(loaded.ok()) << loaded.status().message();
  EXPECT_EQ(loaded.value(), g);
}

// The file format of releases up to 1.6: 16-bit list lengths.
std::string SerializeVersion1(const HnswGraph& g) {
  const std::string now = g.Serialize();
  const auto put = [](std::string& out, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i)
      out.push_back(static_cast<char>(v >> (8 * i)));
  };
  std::string body = now.substr(HnswGraph::kHeaderBytes, g.node_count() * 8);
  for (uint16_t layer = 0; layer <= g.max_level(); ++layer) {
    for (uint32_t node = 0; node < g.node_count(); ++node) {
      if (g.NodeLevel(node) < layer) continue;
      const NeighborList list = g.Neighbors(node, layer);
      put(body, list.size(), 2);
      for (uint32_t id : list) put(body, id, 4);
    }
  }
  std::string out = now.substr(0, 4);
  put(out, 1, 2);
  out += now.substr(6, 46);
  put(out, body.size(), 4);
  put(out, 0, 4);
  put(out, Crc32(out.data(), out.size()), 4);
  out += body;
  put(out, Crc32(body.data(), body.size()), 4);
  put(out, HnswGraph::kFooterMagic, 4);
  put(out, 1, 2);
  put(out, 0, 6);
  return out;
}

TEST(HnswGraph, ReadsVersion1) {
  const HnswGraph g = MakeFixtureGraph();
  const auto bytes = std::make_shared<std::string>(SerializeVersion1(g));
  auto loaded = HnswGraph::Load(*bytes);
  ASSERT_TRUE(loaded.ok()) << loaded.status().message();
  EXPECT_EQ(loaded.value(), g);
  // Its lists are not aligned, so they are copied.
  auto view = HnswGraph::LoadView(*bytes, bytes);
  ASSERT_TRUE(view.ok());
  EXPECT_FALSE(view.value().is_view());
  EXPECT_EQ(view.value(), g);
}

TEST(HnswGraph, ViewReadsLayer0InPlace) {
  const HnswGraph g = MakeFixtureGraph();
  auto bytes = std::make_shared<std::string>(g.Serialize());
  const std::weak_ptr<std::string> alive = bytes;
  {
    auto loaded = HnswGraph::LoadView(*bytes, bytes);
    ASSERT_TRUE(loaded.ok()) << loaded.status().message();
    bytes.reset();
    EXPECT_FALSE(alive.expired());
    const HnswGraph view = loaded.value();  // copies share the bytes
    EXPECT_TRUE(view.is_view());
    EXPECT_EQ(view, g);
    EXPECT_LT(view.MemoryUsage(), g.MemoryUsage());
    EXPECT_EQ(view.Serialize(), g.Serialize());

    // Changing it moves the lists to the heap first.
    HnswGraph changed = view;
    ASSERT_TRUE(changed.SetNeighbors(2, 0, {0}).ok());
    EXPECT_FALSE(changed.is_view());
    EXPECT_EQ(changed.Neighbors(2, 0), (std::vector<uint32_t>{0}));
    EXPECT_EQ(changed.Neighbors(1, 0), g.Neighbors(1, 0));
    EXPECT_EQ(view, g);
  }
  EXPECT_TRUE(alive.expired());
}

TEST(HnswGraph, EmptyGraphRoundTrip) {
  HnswGraph g(HnswParams{});
  const std::string bytes = g.Serialize();
  auto loaded = HnswGraph::Load(bytes);
  ASSERT_TRUE(loaded.ok()) << loaded.status().message();
  EXPECT_EQ(loaded.value(), g);
  EXPECT_EQ(loaded.value().entry_point(), HnswGraph::kNoEntry);
  EXPECT_EQ(loaded.value().node_count(), 0u);
}

TEST(HnswGraph, CorruptMagicRejected) {
  HnswGraph g = MakeFixtureGraph();
  std::string bytes = g.Serialize();
  bytes[0] = static_cast<char>(bytes[0] ^ 0xFF);
  auto loaded = HnswGraph::Load(bytes);
  EXPECT_FALSE(loaded.ok());
  EXPECT_EQ(loaded.status().code(), StatusCode::kCorruption);
}

TEST(HnswGraph, TruncatedRejected) {
  HnswGraph g = MakeFixtureGraph();
  std::string bytes = g.Serialize();
  bytes.resize(bytes.size() / 2);
  auto loaded = HnswGraph::Load(bytes);
  EXPECT_FALSE(loaded.ok());
}

TEST(HnswBuild, BuildsFixtureWithinDegreeBounds) {
  HnswParams params;
  params.m = 4;
  params.ef_construction = 16;
  params.ef_search_default = 8;
  params.max_layers = 6;

  // Small 2-d grid; enough points that degrees can approach M / M0.
  std::vector<std::vector<float>> vectors;
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      vectors.push_back({static_cast<float>(x), static_cast<float>(y)});
    }
  }

  HnswBuilder builder(Metric::kL2, params, /*rng_seed=*/42);
  auto built = builder.Build(vectors);
  ASSERT_TRUE(built.ok()) << built.status().message();
  const HnswGraph& g = built.value();

  EXPECT_EQ(g.node_count(), 16u);
  EXPECT_NE(g.entry_point(), HnswGraph::kNoEntry);
  EXPECT_LT(g.max_level(), params.max_layers);

  for (uint32_t n = 0; n < g.node_count(); ++n) {
    EXPECT_EQ(g.RowOrdinal(n), n);
    EXPECT_LT(g.NodeLevel(n), params.max_layers);
    for (uint16_t layer = 0; layer <= g.NodeLevel(n); ++layer) {
      const auto& nbrs = g.Neighbors(n, layer);
      const uint32_t limit =
          layer == 0 ? HnswLayer0MaxDegree(params) : params.m;
      EXPECT_LE(nbrs.size(), limit) << "node=" << n << " layer=" << layer;
      for (uint32_t nb : nbrs) {
        EXPECT_NE(nb, n);
        EXPECT_LE(layer, g.NodeLevel(nb));
      }
    }
  }
}

// Outliers between dense clusters get few links into them. A path to each
// exists, but a search must also find it with a narrow beam.
TEST(HnswBuild, FindsEveryRowByItsOwnVector) {
  constexpr uint32_t kDim = 24;
  constexpr uint32_t kRows = 12000;
  std::mt19937 rng(7);
  std::normal_distribution<float> normal;
  std::vector<std::vector<float>> centers(60, std::vector<float>(kDim));
  for (auto& center : centers) {
    for (float& x : center) x = normal(rng);
  }
  std::vector<std::vector<float>> vectors(kRows, std::vector<float>(kDim));
  for (uint32_t i = 0; i < kRows; ++i) {
    const float spread = i % 10 == 0 ? 1.5f : 0.15f;
    for (uint32_t d = 0; d < kDim; ++d) {
      vectors[i][d] = centers[i % 60][d] + spread * normal(rng);
    }
  }
  const auto missed = [&](const HnswGraph& graph) {
    int count = 0;
    for (uint32_t i = 0; i < kRows; ++i) {
      const auto hits =
          HnswSearch(Metric::kCosine, graph, vectors, vectors[i], 1, 32);
      count += hits.empty() || hits[0].first != i;
    }
    return count;
  };
  const HnswBuilder builder(Metric::kCosine, HnswParams{}, 1, 4);
  auto graph = HnswBuilder(builder).Build(vectors);
  ASSERT_TRUE(graph.ok());
  EXPECT_EQ(missed(graph.value()), 0);

  // The same for a graph that continues from one over two thirds of the rows.
  std::vector<float> dense;
  for (const auto& v : vectors) dense.insert(dense.end(), v.begin(), v.end());
  auto store = CompactVectorStore::Encode(VectorEncoding::kFloat32, kDim,
                                          dense.data(), kRows);
  ASSERT_TRUE(store.ok());
  std::vector<uint32_t> all(kRows);
  std::iota(all.begin(), all.end(), 0u);
  const std::vector<uint32_t> part(all.begin(), all.begin() + kRows / 3 * 2);
  auto base = HnswBuilder(builder).Build(store.value(), part, part);
  ASSERT_TRUE(base.ok());
  auto extended =
      HnswBuilder(builder).Extend(base.value(), part, store.value(), all);
  ASSERT_TRUE(extended.ok());
  EXPECT_EQ(missed(extended.value()), 0);
}

TEST(HnswBuild, EmptyAndSingleNode) {
  HnswParams params;
  params.m = 8;
  params.ef_construction = 16;
  params.max_layers = 4;

  HnswBuilder builder(Metric::kL2, params, /*rng_seed=*/1);
  auto empty = builder.Build({});
  ASSERT_TRUE(empty.ok());
  EXPECT_EQ(empty.value().node_count(), 0u);

  auto one = builder.Build({{1.0f, 0.0f}});
  ASSERT_TRUE(one.ok()) << one.status().message();
  EXPECT_EQ(one.value().node_count(), 1u);
  EXPECT_EQ(one.value().entry_point(), 0u);
  EXPECT_TRUE(one.value().Neighbors(0, 0).empty());
}

TEST(HnswBuild, SelectNeighborsHeuristicPrefersDiversity) {
  // base (0,0); A and B clustered on +x; C on +y.
  // Top-2 by distance alone would keep A,B; heuristic keeps A,C.
  const std::vector<float> base = {0.0f, 0.0f};
  const std::vector<float> a = {1.0f, 0.0f};
  const std::vector<float> b = {1.1f, 0.0f};
  const std::vector<float> c = {0.0f, 1.0f};

  std::vector<std::pair<uint32_t, VectorView>> cands = {
      {10, a}, {11, b}, {12, c}};

  auto picked = HnswBuilder::SelectNeighborsHeuristic(Metric::kL2, base, cands,
                                                      /*max_keep=*/2);
  ASSERT_EQ(picked.size(), 2u);
  EXPECT_EQ(picked[0], 10u);  // nearest overall
  EXPECT_EQ(picked[1], 12u);  // diverse axis, not clustered B

  // Plain closest-2 would be A then B — confirm B loses to the heuristic.
  EXPECT_TRUE(std::find(picked.begin(), picked.end(), 11u) == picked.end());
}

TEST(HnswBuild, HeuristicRespectsMaxKeep) {
  const std::vector<float> base = {0.0f, 0.0f};
  std::vector<std::pair<uint32_t, VectorView>> cands;
  const std::vector<std::vector<float>> pts = {
      {1.0f, 0.0f}, {0.0f, 1.0f}, {-1.0f, 0.0f}, {0.0f, -1.0f}};
  for (uint32_t i = 0; i < pts.size(); ++i) {
    cands.emplace_back(i, VectorView{pts[i]});
  }
  auto picked =
      HnswBuilder::SelectNeighborsHeuristic(Metric::kDot, base, cands, 3);
  EXPECT_LE(picked.size(), 3u);
  EXPECT_FALSE(picked.empty());
}

float RecallAtK(const std::vector<SearchHit>& approx,
                const std::vector<SearchHit>& truth) {
  if (truth.empty()) return 1.0f;
  std::vector<RowId> want;
  want.reserve(truth.size());
  for (const auto& h : truth) want.push_back(h.id);
  std::sort(want.begin(), want.end());
  size_t hits = 0;
  for (const auto& h : approx) {
    if (std::binary_search(want.begin(), want.end(), h.id)) ++hits;
  }
  return static_cast<float>(hits) / static_cast<float>(truth.size());
}

TEST(HnswSearch, EmptyAndSingleNode) {
  HnswParams params;
  params.m = 4;
  params.ef_construction = 8;
  params.ef_search_default = 4;
  params.max_layers = 4;

  auto empty = BuildHnswIndex(Metric::kL2, params, {});
  ASSERT_NE(empty, nullptr);
  EXPECT_EQ(empty->size(), 0u);
  const std::vector<float> q = {1.0f, 0.0f};
  EXPECT_TRUE(empty->Search(q, 5, 16).empty());

  const std::vector<float> v = {1.0f, 0.0f};
  std::vector<IndexEntry> one = {{"only", v}};
  auto index = BuildHnswIndex(Metric::kL2, params, std::move(one));
  ASSERT_EQ(index->size(), 1u);
  auto hits = index->Search(v, 3, /*ef_search=*/8);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "only");
}

TEST(HnswSearch, RecallVsExactAtHighEf) {
  HnswParams params;
  params.m = 8;
  params.ef_construction = 64;
  params.ef_search_default = 32;
  params.max_layers = 8;

  // Small 2-d grid fixture (64 points). Own vectors first so IndexEntry
  // views stay valid (no reallocation while building entries).
  std::vector<std::vector<float>> data;
  data.reserve(64);
  for (int y = 0; y < 8; ++y) {
    for (int x = 0; x < 8; ++x) {
      data.push_back({static_cast<float>(x), static_cast<float>(y)});
    }
  }
  std::vector<IndexEntry> entries;
  entries.reserve(data.size());
  for (size_t i = 0; i < data.size(); ++i) {
    entries.push_back({"row-" + std::to_string(i), data[i]});
  }

  std::vector<IndexEntry> exact_entries = entries;
  std::vector<IndexEntry> hnsw_entries = entries;
  auto exact = BuildExactIndex(Metric::kL2, std::move(exact_entries));
  auto hnsw = BuildHnswIndex(Metric::kL2, params, std::move(hnsw_entries),
                             /*rng_seed=*/7);
  ASSERT_EQ(exact->size(), 64u);
  ASSERT_EQ(hnsw->size(), 64u);

  constexpr uint32_t k = 10;
  constexpr uint32_t ef_high = 128;
  float sum_recall = 0.0f;
  int queries = 0;
  // Query near each grid point and a few off-grid centers.
  for (int y = 0; y < 8; y += 2) {
    for (int x = 0; x < 8; x += 2) {
      const std::vector<float> query = {static_cast<float>(x) + 0.25f,
                                        static_cast<float>(y) + 0.25f};
      auto truth = exact->Search(query, k, /*ef_search=*/0);
      auto approx = hnsw->Search(query, k, ef_high);
      ASSERT_EQ(truth.size(), k);
      ASSERT_EQ(approx.size(), k);
      sum_recall += RecallAtK(approx, truth);
      ++queries;
    }
  }
  ASSERT_GT(queries, 0);
  const float mean_recall = sum_recall / static_cast<float>(queries);
  EXPECT_GE(mean_recall, 0.9f) << "mean recall@10 @ ef=" << ef_high;
}

// Many rows with the same few vectors, as bit vectors have: a search that asks
// for all of them must not end within one group of copies.
TEST(HnswSearch, FindsEveryRowAmongManyCopies) {
  HnswParams params;
  params.m = 8;
  params.ef_construction = 64;
  params.ef_search_default = 32;
  params.max_layers = 8;
  constexpr uint32_t kRows = 2000;
  for (uint32_t distinct : {1u, 2u, 4u}) {
    std::vector<std::vector<float>> data;
    std::vector<IndexEntry> entries;
    for (uint32_t i = 0; i < kRows; ++i) {
      const uint32_t v = i * 7 % distinct;
      data.push_back({static_cast<float>(v & 1), static_cast<float>(v >> 1)});
    }
    for (uint32_t i = 0; i < kRows; ++i) {
      entries.push_back({"row-" + std::to_string(i), data[i]});
    }
    const auto index =
        BuildHnswIndex(Metric::kL2, params, std::move(entries), /*rng_seed=*/3);
    for (const std::vector<float>& query :
         {std::vector<float>{0, 0}, std::vector<float>{1, 1}}) {
      EXPECT_EQ(index->Search(query, kRows, kRows).size(), kRows)
          << distinct << " distinct vectors";
    }
  }
}

TEST(HnswSearch, EfSearchDefaultWhenZero) {
  HnswParams params;
  params.m = 4;
  params.ef_construction = 16;
  params.ef_search_default = 16;
  params.max_layers = 4;

  std::vector<std::vector<float>> vectors;
  vectors.reserve(9);
  for (int i = 0; i < 9; ++i) {
    vectors.push_back({static_cast<float>(i), 0.0f});
  }
  HnswBuilder builder(Metric::kL2, params, /*rng_seed=*/3);
  auto built = builder.Build(vectors);
  ASSERT_TRUE(built.ok()) << built.status().message();

  const std::vector<float> query = {4.0f, 0.0f};
  auto with_default =
      HnswSearch(Metric::kL2, built.value(), vectors, query, /*top_k=*/3,
                 /*ef_search=*/0);
  auto with_explicit = HnswSearch(Metric::kL2, built.value(), vectors, query,
                                  /*top_k=*/3, params.ef_search_default);
  ASSERT_EQ(with_default.size(), with_explicit.size());
  for (size_t i = 0; i < with_default.size(); ++i) {
    EXPECT_EQ(with_default[i].first, with_explicit[i].first);
    EXPECT_FLOAT_EQ(with_default[i].second, with_explicit[i].second);
  }
}

// Rebuild-from-rows indexes only live vectors (skips tombstones).
TEST(HnswSearch, RebuildFromLiveRowsSkipsTombstones) {
  HnswParams params;
  params.m = 4;
  params.ef_construction = 16;
  params.ef_search_default = 8;
  params.max_layers = 4;

  Row live_a;
  live_a.id = "live-a";
  live_a.vector = {1.0f, 0.0f};
  live_a.timestamp = 10;
  Row dead;
  dead.id = "dead";
  dead.vector = {0.0f, 1.0f};
  dead.timestamp = 11;
  dead.tombstone = true;
  Row live_b;
  live_b.id = "live-b";
  live_b.vector = {0.9f, 0.1f};
  live_b.timestamp = 12;

  std::vector<Row> rows = {live_a, dead, live_b};
  auto index =
      RebuildHnswFromLiveRows(Metric::kL2, params, rows, /*rng_seed=*/3);
  ASSERT_NE(index, nullptr);
  EXPECT_EQ(index->size(), 2u);

  const std::vector<float> query = {1.0f, 0.0f};
  auto hits = index->Search(query, 10, /*ef_search=*/32);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "live-a");
  for (const auto& h : hits) {
    EXPECT_NE(h.id, "dead");
  }
}
TEST(HnswSearch, BruteForcePathMatchesExactForSmallGraph) {
  HnswParams params;
  params.m = 8;
  params.ef_construction = 32;
  params.ef_search_default = 16;
  params.max_layers = 8;

  std::vector<std::vector<float>> data;
  for (int i = 0; i < 64; ++i) {
    data.push_back({static_cast<float>(i % 8), static_cast<float>(i / 8)});
  }
  std::vector<IndexEntry> entries;
  entries.reserve(data.size());
  for (size_t i = 0; i < data.size(); ++i) {
    entries.push_back({"row-" + std::to_string(i), data[i]});
  }

  std::vector<IndexEntry> exact_entries = entries;
  std::vector<IndexEntry> hnsw_entries = entries;
  auto exact = BuildExactIndex(Metric::kL2, std::move(exact_entries));
  auto hnsw = BuildHnswIndex(Metric::kL2, params, std::move(hnsw_entries),
                             /*rng_seed=*/11);
  ASSERT_NE(hnsw, nullptr);
  ASSERT_EQ(hnsw->size(), 64u);
  ASSERT_LE(hnsw->size(), hnsw_internal::kBruteForceThreshold);

  const std::vector<float> query = {3.5f, 3.5f};
  constexpr uint32_t k = 10;
  auto truth = exact->Search(query, k, 0);
  auto approx = hnsw->Search(query, k, /*ef_search=*/16);
  EXPECT_GE(RecallAtK(approx, truth), 0.95f);
}

TEST(HnswSearch, CosineNormCacheOverloadMatchesBuild) {
  HnswParams params;
  params.m = 8;
  params.ef_construction = 32;
  params.ef_search_default = 32;
  params.max_layers = 8;

  std::vector<std::vector<float>> data = {
      {1.0f, 0.0f}, {0.0f, 1.0f}, {0.7f, 0.7f}};
  std::vector<IndexEntry> entries;
  for (size_t i = 0; i < data.size(); ++i) {
    entries.push_back({"r" + std::to_string(i), data[i]});
  }
  HnswBuilder builder(Metric::kCosine, params, 1);
  auto built = builder.Build(data);
  ASSERT_TRUE(built.ok());

  const std::vector<float> query = {1.0f, 0.0f};
  const auto via_build =
      HnswSearch(Metric::kCosine, built.value(), data, query, 2, 32);
  const auto norms = hnsw_internal::BuildNormCache(Metric::kCosine, data);
  const auto via_cache =
      HnswSearch(Metric::kCosine, built.value(), data, norms, query, 2, 32);
  ASSERT_EQ(via_build.size(), via_cache.size());
  for (size_t i = 0; i < via_build.size(); ++i) {
    EXPECT_EQ(via_build[i].first, via_cache[i].first);
    EXPECT_FLOAT_EQ(via_build[i].second, via_cache[i].second);
  }

  const std::vector<float> bad_norms = {1.0f};
  EXPECT_TRUE(
      HnswSearch(Metric::kCosine, built.value(), data, bad_norms, query, 2, 32)
          .empty());
}

TEST(HnswSearch, LoadHnswIndexFromGraphRoundTrip) {
  HnswParams params;
  params.m = 8;
  params.ef_construction = 32;
  params.ef_search_default = 32;
  params.max_layers = 8;

  std::vector<Row> rows;
  rows.push_back(Row{.id = "a", .vector = {1.0f, 0.0f}, .timestamp = 1});
  rows.push_back(Row{.id = "b", .vector = {0.0f, 1.0f}, .timestamp = 2});
  rows.push_back(Row{.id = "c", .vector = {0.7f, 0.7f}, .timestamp = 3});

  auto built = RebuildHnswFromLiveRows(Metric::kCosine, params, rows, 3);
  ASSERT_NE(built, nullptr);
  const std::vector<float> query = {1.0f, 0.0f};
  const auto direct = built->Search(query, 2, 32);

  const std::string path =
      std::string(::testing::TempDir()) + "/aster_load_hnsw_graph.hnsw";
  // Serialize via builder path used in production writes.
  std::vector<std::vector<float>> vectors;
  for (const Row& row : rows) vectors.push_back(row.vector);
  HnswBuilder builder(Metric::kCosine, params, 3);
  auto graph = builder.Build(vectors);
  ASSERT_TRUE(graph.ok());
  ASSERT_TRUE(graph.value().WriteToFile(path).ok());

  auto loaded = HnswGraph::LoadFromFile(path);
  ASSERT_TRUE(loaded.ok());
  auto rehydrated =
      LoadHnswIndexFromGraph(Metric::kCosine, std::move(loaded).value(), rows);
  ASSERT_NE(rehydrated, nullptr);
  const auto via_file = rehydrated->Search(query, 2, 32);
  ASSERT_EQ(direct.size(), via_file.size());
  for (size_t i = 0; i < direct.size(); ++i) {
    EXPECT_EQ(direct[i].id, via_file[i].id);
  }
}

#else
TEST(HnswParams, TypeOmittedUnderTiny) {
  static_assert(ASTER_ENABLE_HNSW == 0);
  SUCCEED();
}
#endif

}  // namespace
}  // namespace aster
