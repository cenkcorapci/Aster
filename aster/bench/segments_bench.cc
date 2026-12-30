// How a search over many segments of one collection behaves: CPU time, latency
// and recall for a growing number of segments with the same number of rows in
// all.
//
//   bazel run -c opt //aster/bench:segments_bench -- \
//     --rows 32768 --dim 768 --encoding int8 --index flat --segments 1,8,32
//
// Rows lie around cluster centers in a space of few dimensions (--latent) that
// is turned into --dim, about as embeddings do. --moved P gives all rows of P
// percent of the clusters a new vector after the segments were written, which
// leaves the old ones behind as stale rows. `joint` is a search whose scans
// share what they found (Db::Options::joint_scans), `apart` the same without;
// the two take turns, and the best round of each counts.

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "aster/db/db.h"

namespace {

using Clock = std::chrono::steady_clock;

double CpuSeconds() {
  rusage usage{};
  ::getrusage(RUSAGE_SELF, &usage);
  const auto seconds = [](const timeval& t) {
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6;
  };
  return seconds(usage.ru_utime) + seconds(usage.ru_stime);
}

class Points {
 public:
  Points(uint32_t dim, uint32_t latent, uint32_t clusters)
      : dim_(dim), latent_(latent), turn_(size_t{dim} * latent) {
    for (float& x : turn_) x = normal_(rng_);
    centers_.resize(clusters);
    for (auto& center : centers_) {
      for (uint32_t i = 0; i < latent_; ++i) center.push_back(normal_(rng_));
    }
  }

  std::vector<float> Near(size_t cluster) {
    std::vector<float> in = centers_[cluster];
    for (float& x : in) x += 0.5f * normal_(rng_);
    std::vector<float> out(dim_);
    for (uint32_t d = 0; d < dim_; ++d) {
      for (uint32_t i = 0; i < latent_; ++i) {
        out[d] += turn_[size_t{d} * latent_ + i] * in[i];
      }
      out[d] += 0.05f * normal_(rng_);
    }
    return out;
  }

  void Move(size_t cluster) {
    for (float& x : centers_[cluster]) x = normal_(rng_);
  }
  size_t clusters() const { return centers_.size(); }

 private:
  uint32_t dim_, latent_;
  std::mt19937 rng_{7};
  std::normal_distribution<float> normal_;
  std::vector<float> turn_;
  std::vector<std::vector<float>> centers_;
};

}  // namespace

int main(int argc, char** argv) {
  std::map<std::string, std::string> flags = {
      {"rows", "32768"},  {"dim", "768"},       {"encoding", "int8"},
      {"index", "flat"},  {"metric", "cosine"}, {"segments", "1,4,8,16,32"},
      {"queries", "500"}, {"top_k", "10"},      {"ef", "0"},
      {"probes", "0"},    {"latent", "24"},     {"clusters", "200"},
      {"moved", "0"},     {"rounds", "3"}};
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string name = argv[i][0] == '-' ? argv[i] + 2 : "";
    if (flags.count(name) == 0) {
      std::fprintf(stderr, "unknown flag %s\n", argv[i]);
      return 2;
    }
    flags[name] = argv[i + 1];
  }
  const auto number = [&](const char* name) {
    return static_cast<uint32_t>(
        std::strtoul(flags[name].c_str(), nullptr, 10));
  };
  const auto list = [&](const char* name) {
    std::vector<uint32_t> out;
    for (const char* p = flags[name].c_str(); *p != '\0';) {
      char* end = nullptr;
      out.push_back(static_cast<uint32_t>(std::strtoul(p, &end, 10)));
      p = *end == ',' ? end + 1 : end;
      if (end == flags[name].c_str()) break;
    }
    return out;
  };
  const uint32_t rows = number("rows");
  const uint32_t queries = number("queries");
  const uint32_t top_k = number("top_k");
  const std::map<std::string, aster::VectorEncoding> encodings = {
      {"float32", aster::VectorEncoding::kFloat32},
      {"float16", aster::VectorEncoding::kFloat16},
      {"int10", aster::VectorEncoding::kInt10},
      {"int8", aster::VectorEncoding::kInt8Sq}};

  for (const uint32_t segments : list("segments")) {
    aster::Db::Options options;
    options.dimension = number("dim");
    options.metric = flags["metric"] == "l2"    ? aster::Metric::kL2
                     : flags["metric"] == "dot" ? aster::Metric::kDot
                                                : aster::Metric::kCosine;
    options.vector_encoding = encodings.at(flags["encoding"]);
    options.index = flags["index"] == "hnsw"  ? aster::IndexKind::kHnsw
                    : flags["index"] == "ivf" ? aster::IndexKind::kIvf
                                              : aster::IndexKind::kFlat;
    options.memtable_flush_bytes = size_t{1} << 40;
    options.compaction_tier_threshold = 0;
    options.max_segments_before_compact = 0;
    options.idle_compaction_ms = 0;
    aster::Db joint(options);
    options.joint_scans = false;
    aster::Db apart(options);
    const auto write = [&](std::vector<aster::Row>* batch) {
      const bool ok =
          joint.UpsertBatch(*batch).ok() && apart.UpsertBatch(*batch).ok();
      batch->clear();
      return ok;
    };

    Points points(number("dim"), number("latent"), number("clusters"));
    aster::Timestamp now = 1;
    std::vector<aster::Row> batch;
    for (uint32_t i = 0; i < rows; ++i) {
      aster::Row row;
      row.id = "row-" + std::to_string(i);
      row.vector = points.Near(i * 7919u % points.clusters());
      row.timestamp = now++;
      batch.push_back(std::move(row));
      if (i + 1 == rows || (i + 1) % (rows / segments) == 0) {
        if (!write(&batch) || !joint.Flush().ok() || !apart.Flush().ok()) {
          return 1;
        }
      }
    }
    if (!joint.BuildPendingIndexes().ok() ||
        !apart.BuildPendingIndexes().ok()) {
      return 1;
    }

    std::vector<std::vector<float>> asked;
    for (uint32_t q = 0; q < queries; ++q) {
      asked.push_back(points.Near(q % points.clusters()));
    }
    const auto moved =
        static_cast<size_t>(number("moved") * points.clusters() / 100);
    for (size_t c = 0; c < moved; ++c) points.Move(c);
    for (uint32_t i = 0; moved > 0 && i < rows; ++i) {
      const size_t c = i * 7919u % points.clusters();
      if (c >= moved) continue;
      aster::Row row;
      row.id = "row-" + std::to_string(i);
      row.vector = points.Near(c);
      row.timestamp = now++;
      batch.push_back(std::move(row));
    }
    if (!batch.empty() && !write(&batch)) return 1;

    aster::SearchRequest request;
    request.top_k = top_k;
    // Looking at this many candidates makes the answer exact.
    std::vector<std::set<std::string>> truth;
    for (const auto& vector : asked) {
      request.vector = vector;
      request.ef_search = rows;
      request.probes = rows;
      std::set<std::string> ids;
      for (const auto& hit : apart.Search(request)) ids.insert(hit.id);
      truth.push_back(std::move(ids));
    }
    for (const uint32_t ef : list("ef")) {
      request.ef_search = ef;
      request.probes = number("probes");
      struct Result {
        double cpu = 1e300;
        std::vector<double> ms;
        std::vector<double> recall;
      } results[2];
      const aster::Db* const dbs[2] = {&apart, &joint};
      for (uint32_t round = 0; round < number("rounds"); ++round) {
        for (size_t which = 0; which < 2; ++which) {
          Result& result = results[which];
          result.recall.clear();
          std::vector<double> took;
          const double before = CpuSeconds();
          for (uint32_t q = 0; q < queries; ++q) {
            request.vector = asked[q];
            const auto begin = Clock::now();
            const auto hits = dbs[which]->Search(request);
            took.push_back(
                std::chrono::duration<double, std::milli>(Clock::now() - begin)
                    .count());
            double found = 0;
            for (const auto& hit : hits) {
              found += static_cast<double>(truth[q].count(hit.id));
            }
            result.recall.push_back(found /
                                    static_cast<double>(truth[q].size()));
          }
          result.cpu =
              std::min(result.cpu, (CpuSeconds() - before) * 1e6 / queries);
          std::sort(took.begin(), took.end());
          if (result.ms.empty() || took[queries / 2] < result.ms[queries / 2]) {
            result.ms = took;
          }
        }
      }
      for (size_t which = 0; which < 2; ++which) {
        Result& result = results[which];
        std::sort(result.recall.begin(), result.recall.end());
        double sum = 0, worst = 0;
        for (double r : result.recall) sum += r;
        const size_t tail = std::max<size_t>(1, queries / 20);
        for (size_t i = 0; i < tail; ++i) worst += result.recall[i];
        std::printf(
            "segments=%-3u ef=%-4u %s cpu_us=%-7.1f p50_ms=%.4f p95_ms=%.4f "
            "recall=%.4f worst5%%=%.4f\n",
            segments, ef, which == 0 ? "apart" : "joint", result.cpu,
            result.ms[queries / 2], result.ms[queries * 95 / 100],
            sum / queries, worst / static_cast<double>(tail));
      }
      std::fflush(stdout);
    }
  }
  return 0;
}
