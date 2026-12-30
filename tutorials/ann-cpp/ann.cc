// How good and how fast is approximate search? Compares it with the exact
// answer.
//   ann [vectors] [dimension]
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

#include "aster_client.h"

using namespace aster::client;
using Clock = std::chrono::steady_clock;
using Vector = std::vector<float>;

constexpr int kQueries = 200;
constexpr int kTop = 10;

// Points around a few hundred centres: real embeddings are grouped too, and
// evenly spread random vectors have no neighbourhoods worth finding.
class Generator {
 public:
  explicit Generator(int dimension) {
    for (int i = 0; i < 300; ++i)
      centres_.push_back(Noise(1.0f, Vector(dimension)));
  }
  Vector Next() { return Noise(0.6f, centres_[random_() % centres_.size()]); }

 private:
  Vector Noise(float spread, Vector around) {
    std::normal_distribution<float> noise(0, spread);
    for (float& x : around) x += noise(random_);
    return around;
  }
  std::mt19937 random_{7};
  std::vector<Vector> centres_;
};

float Cosine(const Vector& a, const Vector& b) {
  float dot = 0, aa = 0, bb = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    dot += a[i] * b[i];
    aa += a[i] * a[i];
    bb += b[i] * b[i];
  }
  return dot / std::sqrt(aa * bb);
}

// The exact answer: compare with everything, keep the best.
std::unordered_set<std::string> Exact(const std::vector<Vector>& all,
                                      const Vector& query) {
  std::vector<float> scores(all.size());
  for (size_t i = 0; i < all.size(); ++i) scores[i] = Cosine(all[i], query);
  std::vector<int> order(all.size());
  std::iota(order.begin(), order.end(), 0);
  std::partial_sort(order.begin(), order.begin() + kTop, order.end(),
                    [&](int a, int b) { return scores[a] > scores[b]; });
  std::unordered_set<std::string> best;
  for (int i = 0; i < kTop; ++i) best.insert(std::to_string(order[i]));
  return best;
}

double Milliseconds(Clock::duration d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

int main(int argc, char** argv) {
  const int count = argc > 1 ? std::atoi(argv[1]) : 50'000;
  const int dimension = argc > 2 ? std::atoi(argv[2]) : 128;
  const char* url = std::getenv("ASTER_URL");

  Generator next(dimension);
  std::vector<Vector> vectors(count), queries(kQueries);
  for (Vector& v : vectors) v = next.Next();
  for (Vector& q : queries) q = next.Next();

  Client aster =
      Client::Builder().Url(url ? url : "http://127.0.0.1:8080").Build();
  Collection points = aster.NewCollection("ann")
                          .Dimension(dimension)
                          .Metric("cosine")
                          .HnswM(16)
                          .HnswEfConstruction(128)
                          .Create();

  const auto load = Clock::now();
  std::vector<Document> batch;
  for (int i = 0; i < count; ++i) {
    batch.push_back(
        Document::Builder(std::to_string(i)).Vector(vectors[i]).Build());
    if (batch.size() == 1000 || i + 1 == count) {
      points.UpsertBatch(batch);
      batch.clear();
    }
  }
  // Seal what is in memory and build one graph, so that every run measures the
  // same.
  points.Flush();
  points.Compact();
  std::printf("%d vectors of %d dimensions in %.1f s\n\n", count, dimension,
              Milliseconds(Clock::now() - load) / 1000);

  std::vector<std::unordered_set<std::string>> truth;
  const auto scan = Clock::now();
  for (const Vector& q : queries) truth.push_back(Exact(vectors, q));
  std::printf("exact scan      %8.2f ms per query\n\n",
              Milliseconds(Clock::now() - scan) / kQueries);

  std::printf("%9s %10s %8s %8s\n", "ef_search", "recall@10", "p50 ms",
              "p95 ms");
  for (const int ef : {10, 20, 40, 80, 160, 320}) {
    int found = 0;
    std::vector<double> times;
    for (int q = 0; q < kQueries; ++q) {
      const auto start = Clock::now();
      const auto hits = points.Query(queries[q]).TopK(kTop).EfSearch(ef).Run();
      times.push_back(Milliseconds(Clock::now() - start));
      for (const Hit& hit : hits) found += truth[q].count(hit.id);
    }
    std::sort(times.begin(), times.end());
    std::printf("%9d %10.3f %8.2f %8.2f\n", ef, found / double(kQueries * kTop),
                times[kQueries / 2], times[kQueries * 95 / 100]);
  }
  points.Drop();
}
