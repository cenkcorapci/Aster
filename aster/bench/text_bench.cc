// Speed and size of the inverted index, over synthetic texts and sparse
// vectors with a natural distribution of terms.
//   bazel run -c opt //aster/bench:text_bench -- [rows] [terms]

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>

#include "aster/columns/column.h"
#include "aster/columns/postings.h"
#include "aster/core/hash.h"

using namespace aster;

namespace {
double Seconds(auto&& f) {
  const auto begin = std::chrono::steady_clock::now();
  f();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - begin)
      .count();
}
}  // namespace

int main(int argc, char** argv) {
  const auto rows =
      static_cast<uint32_t>(argc > 1 ? std::atoi(argv[1]) : 300'000);
  const auto vocabulary =
      static_cast<uint32_t>(argc > 2 ? std::atoi(argv[2]) : 200'000);
  std::mt19937_64 rng(1);
  // Zipf's law: the frequency of the n-th term is proportional to 1 / n.
  const auto term = [&] {
    const double u = static_cast<double>(rng() >> 11) / 9007199254740992.0;
    return static_cast<uint32_t>(std::pow(double{1} + vocabulary, u)) - 1;
  };
  for (const bool text : {true, false}) {
    PostingBuilder builder(text, rows);
    const int length = text ? 60 : 120;  // SPLADE has about 120 weights
    uint64_t postings = 0;
    std::vector<TermCount> terms;
    for (uint32_t row = 0; row < rows; ++row) {
      std::map<uint32_t, uint32_t> counts;
      for (int k = 0; k < length; ++k)
        ++counts[text ? term() : std::max(term(), 5u) % 30522];
      postings += counts.size();
      if (text) {
        terms.clear();
        for (const auto& [t, n] : counts)
          terms.push_back({Hash64(std::to_string(t)), n});
        builder.AddText(row, terms, static_cast<uint32_t>(length));
      } else {
        SparseVector v;
        for (const auto& [t, n] : counts) {
          v.indices.push_back(t);
          v.values.push_back(static_cast<float>(
              std::exp(std::normal_distribution<double>(-0.5, 0.7)(rng))));
        }
        builder.AddSparse(row, SparseValue(v).value());
      }
    }
    std::string payload;
    const double build =
        Seconds([&] { payload = std::move(builder).Finish(); });
    const auto index = PostingIndex::Parse(payload, rows).value();
    std::printf(
        "%s: %u rows, %.1f M postings, %.2f bytes each, sorted and written in "
        "%.1f s\n",
        text ? "text" : "sparse", rows, postings / 1e6,
        static_cast<double>(payload.size()) / postings, build);
    for (const int words :
         text ? std::vector<int>{1, 3, 8} : std::vector<int>{10, 30, 60}) {
      std::vector<double> times;
      for (int q = 0; q < 200; ++q) {
        PostingIndex::Request request;
        request.bm25.rows = rows;
        request.bm25.average_length = length;
        std::map<uint64_t, float> wanted;
        while (wanted.size() < static_cast<size_t>(words)) {
          const uint32_t t = text ? term() : std::max(term(), 5u) % 30522;
          if (text) {
            const uint64_t key = Hash64(std::to_string(t));
            wanted[key] = Bm25::Idf(rows, index.RowsWith(key));
          } else {
            wanted[t] = static_cast<float>(
                std::exp(std::normal_distribution<double>(-0.5, 0.7)(rng)));
          }
        }
        for (const auto& [k, w] : wanted) request.terms.push_back({k, w});
        times.push_back(Seconds([&] { (void)index.Search(request); }));
      }
      std::sort(times.begin(), times.end());
      std::printf("  %2d terms: p50 %.2f ms, p95 %.2f ms\n", words,
                  times[100] * 1e3, times[190] * 1e3);
    }
  }
}
