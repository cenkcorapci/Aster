// In-process ANN bench over raw float32 corpora (ann-benchmarks dumps).
//
//   bazel run -c opt //aster/bench:ann_raw_bench -- \
//     --train train.f32 --queries queries.f32 --gt gt.i32 \
//     --n 60000 --nq 1000 --dim 784 --k-gt 100 --metric l2
//
// Prints speed and recall for every --ef. With --tagged P, P percent of the
// rows have a tag, and exact search among them is compared with fast_tags. With
// --self N, about N rows are also searched by their own vector.
// docs/ram-efficiency.md and benchmarks/aster_lab use it.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "aster/db/db.h"
#include "aster/vector/distance.h"
#include "aster/vector/vector_encoding.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Lat {
  std::vector<double> ms;
  void Add(double v) { ms.push_back(v); }
  double Mean() const {
    double sum = 0;
    for (double v : ms) sum += v;
    return ms.empty() ? 0 : sum / static_cast<double>(ms.size());
  }
  double Pct(double p) const {
    if (ms.empty()) return 0;
    std::vector<double> s = ms;
    std::sort(s.begin(), s.end());
    const double k = (s.size() - 1) * (p / 100.0);
    const size_t f = static_cast<size_t>(std::floor(k));
    const size_t c = static_cast<size_t>(std::ceil(k));
    if (f == c) return s[f];
    return s[f] * (c - k) + s[c] * (k - f);
  }
};

bool ReadFloats(const std::string& path, size_t count,
                std::vector<float>* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out->resize(count);
  in.read(reinterpret_cast<char*>(out->data()),
          static_cast<std::streamsize>(count * sizeof(float)));
  return static_cast<size_t>(in.gcount()) == count * sizeof(float);
}

bool ReadInts(const std::string& path, size_t count,
              std::vector<int32_t>* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out->resize(count);
  in.read(reinterpret_cast<char*>(out->data()),
          static_cast<std::streamsize>(count * sizeof(int32_t)));
  return static_cast<size_t>(in.gcount()) == count * sizeof(int32_t);
}

aster::Metric ParseMetric(const char* s) {
  if (std::strcmp(s, "cosine") == 0 || std::strcmp(s, "angular") == 0) {
    return aster::Metric::kCosine;
  }
  if (std::strcmp(s, "dot") == 0 || std::strcmp(s, "ip") == 0) {
    return aster::Metric::kDot;
  }
  return aster::Metric::kL2;
}

aster::VectorEncoding ParseEnc(const char* s) {
  if (std::strcmp(s, "float16") == 0) return aster::VectorEncoding::kFloat16;
  if (std::strcmp(s, "int10") == 0) return aster::VectorEncoding::kInt10;
  if (std::strcmp(s, "int8_sq") == 0) return aster::VectorEncoding::kInt8Sq;
  if (std::strcmp(s, "binary_rabitq") == 0) {
    return aster::VectorEncoding::kBinaryRabitq;
  }
  return aster::VectorEncoding::kFloat32;
}

}  // namespace

int main(int argc, char** argv) {
  std::string train_path, query_path, gt_path;
  std::string metric_name = "l2";
  std::string encoding_name = "float32";
  size_t n = 0, nq = 0;
  uint32_t dim = 0, k_gt = 100, top_k = 10;
  std::vector<uint32_t> efs = {128};
  uint32_t m = 16, ef_construction = 200;
  bool exact = false;
  bool single_upsert = false;
  double tagged = 0;  // percent of the rows
  size_t self = 0;    // rows to search by their own vector

  for (int i = 1; i < argc; ++i) {
    auto need = [&](const char* flag) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", flag);
        std::exit(2);
      }
      return argv[++i];
    };
    if (std::strcmp(argv[i], "--train") == 0) {
      train_path = need("--train");
    } else if (std::strcmp(argv[i], "--queries") == 0) {
      query_path = need("--queries");
    } else if (std::strcmp(argv[i], "--gt") == 0) {
      gt_path = need("--gt");
    } else if (std::strcmp(argv[i], "--n") == 0) {
      n = static_cast<size_t>(std::strtoull(need("--n"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--nq") == 0) {
      nq = static_cast<size_t>(std::strtoull(need("--nq"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--dim") == 0) {
      dim = static_cast<uint32_t>(std::strtoul(need("--dim"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--k-gt") == 0) {
      k_gt = static_cast<uint32_t>(std::strtoul(need("--k-gt"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--top-k") == 0) {
      top_k = static_cast<uint32_t>(std::strtoul(need("--top-k"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--ef") == 0) {
      // One value or a comma-separated sweep over a single loaded index.
      efs.clear();
      for (const char* p = need("--ef"); *p != '\0';) {
        char* end = nullptr;
        efs.push_back(static_cast<uint32_t>(std::strtoul(p, &end, 10)));
        if (end == p || efs.back() == 0) {
          std::fprintf(stderr, "bad --ef\n");
          return 2;
        }
        p = *end == ',' ? end + 1 : end;
      }
    } else if (std::strcmp(argv[i], "--m") == 0) {
      m = static_cast<uint32_t>(std::strtoul(need("--m"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--ef-construction") == 0) {
      ef_construction = static_cast<uint32_t>(
          std::strtoul(need("--ef-construction"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--metric") == 0) {
      metric_name = need("--metric");
    } else if (std::strcmp(argv[i], "--encoding") == 0) {
      encoding_name = need("--encoding");
    } else if (std::strcmp(argv[i], "--self") == 0) {
      self = static_cast<size_t>(std::strtoull(need("--self"), nullptr, 10));
    } else if (std::strcmp(argv[i], "--exact") == 0) {
      exact = true;
    } else if (std::strcmp(argv[i], "--tagged") == 0) {
      tagged = std::strtod(need("--tagged"), nullptr);
    } else if (std::strcmp(argv[i], "--single-upsert") == 0) {
      single_upsert = true;
    } else {
      std::fprintf(stderr, "unknown flag %s\n", argv[i]);
      return 2;
    }
  }

  if (train_path.empty() || query_path.empty() || gt_path.empty() || n == 0 ||
      nq == 0 || dim == 0) {
    std::fprintf(stderr, "need --train --queries --gt --n --nq --dim\n");
    return 2;
  }

  std::vector<float> train, queries;
  std::vector<int32_t> gt;
  if (!ReadFloats(train_path, n * dim, &train) ||
      !ReadFloats(query_path, nq * dim, &queries) ||
      !ReadInts(gt_path, nq * k_gt, &gt)) {
    std::fprintf(stderr, "failed to read corpus files\n");
    return 1;
  }

  aster::Db::Options opt;
  opt.dimension = dim;
  opt.metric = ParseMetric(metric_name.c_str());
  opt.vector_encoding = ParseEnc(encoding_name.c_str());
  opt.wal_sync = aster::SyncPolicy::kNever;
  opt.memtable_flush_bytes = 1ull << 30;
#if ASTER_ENABLE_HNSW
  opt.background_index_build = !exact;
  opt.hnsw_params.m = m;
  opt.hnsw_params.ef_construction = ef_construction;
  opt.hnsw_params.ef_search_default = efs.front();
#endif
  aster::Db db(opt);

  const auto t_load = Clock::now();
  constexpr size_t kBatch = 1024;
  for (size_t i = 0; i < n; i += kBatch) {
    const size_t end = std::min(n, i + kBatch);
    std::vector<aster::Row> rows;
    rows.reserve(end - i);
    for (size_t j = i; j < end; ++j) {
      aster::Row row;
      row.id = std::to_string(j);
      row.vector.assign(
          train.begin() + static_cast<std::ptrdiff_t>(j * dim),
          train.begin() + static_cast<std::ptrdiff_t>((j + 1) * dim));
      row.timestamp = static_cast<aster::Timestamp>(j + 1);
      // Multiplying by this prime spreads the tagged rows evenly over the ids.
      if (static_cast<double>(j * 2654435761u % 1000000) < tagged * 1e4) {
        row.tags.insert("t");
      }
      rows.push_back(std::move(row));
    }
    if (single_upsert) {
      for (auto& row : rows) {
        if (!db.Upsert(std::move(row)).ok()) {
          std::fprintf(stderr, "upsert failed at %zu\n", i);
          return 1;
        }
      }
    } else if (!db.UpsertBatch(std::move(rows)).ok()) {
      std::fprintf(stderr, "upsert batch failed at %zu\n", i);
      return 1;
    }
  }
  if (!db.Flush().ok()) {
    std::fprintf(stderr, "flush failed\n");
    return 1;
  }
#if ASTER_ENABLE_HNSW
  if (!exact && !db.BuildPendingIndexes().ok()) {
    std::fprintf(stderr, "index build failed\n");
    return 1;
  }
#endif
  const double load_sec =
      std::chrono::duration<double>(Clock::now() - t_load).count();

  const auto search_one = [&](size_t qi, uint32_t ef) {
    aster::SearchRequest req;
    req.vector.assign(
        queries.begin() + static_cast<std::ptrdiff_t>(qi * dim),
        queries.begin() + static_cast<std::ptrdiff_t>((qi + 1) * dim));
    req.top_k = top_k;
    req.ef_search = ef;
    return db.Search(req);
  };
  if (tagged > 0) {
    // Exact and fast search among the rows with the tag.
    std::vector<std::vector<aster::SearchHit>> exact_hits(nq);
    for (const uint32_t ef : efs) {
      double seconds[2] = {0, 0};
      double kth_ok = 0;
      size_t returned = 0;
      for (int fast = 0; fast < 2; ++fast) {
        for (size_t qi = 0; qi < nq; ++qi) {
          aster::SearchRequest req;
          req.vector.assign(
              queries.begin() + static_cast<std::ptrdiff_t>(qi * dim),
              queries.begin() + static_cast<std::ptrdiff_t>((qi + 1) * dim));
          req.top_k = top_k;
          req.ef_search = ef;
          req.tags = {"t"};
          req.fast_tags = fast != 0;
          const auto a = Clock::now();
          auto hits = db.Search(req);
          seconds[fast] +=
              std::chrono::duration<double>(Clock::now() - a).count();
          if (fast == 0) {
            exact_hits[qi] = std::move(hits);
            continue;
          }
          returned += hits.size();
          for (const auto& h : hits) {
            for (const auto& e : exact_hits[qi]) kth_ok += e.id == h.id;
          }
        }
      }
      std::printf(
          "tagged=%.2f%% ef=%u exact_ms=%.4f fast_ms=%.4f recall=%.4f "
          "returned=%.4f\n",
          tagged, ef, seconds[0] * 1e3 / static_cast<double>(nq),
          seconds[1] * 1e3 / static_cast<double>(nq),
          kth_ok / static_cast<double>(nq * top_k),
          static_cast<double>(returned) / static_cast<double>(nq * top_k));
    }
    return 0;
  }
  uint64_t errors = 0;
  for (const uint32_t ef : efs) {
    for (size_t qi = 0; qi < std::min<size_t>(nq, 200); ++qi) {
      search_one(qi, ef);  // warm up
    }
    Lat lat;
    double recall_sum = 0;
    size_t first = 0;
    const auto t_search = Clock::now();
    for (size_t qi = 0; qi < nq; ++qi) {
      const auto a = Clock::now();
      auto hits = search_one(qi, ef);
      lat.Add(
          std::chrono::duration<double, std::milli>(Clock::now() - a).count());
      if (hits.size() != top_k) ++errors;
      std::unordered_set<int32_t> truth;
      for (uint32_t k = 0; k < top_k && k < k_gt; ++k) {
        truth.insert(gt[qi * k_gt + k]);
      }
      if (!hits.empty() && hits[0].id == std::to_string(gt[qi * k_gt])) ++first;
      uint32_t hit = 0;
      for (const auto& h : hits) {
        const int32_t id =
            static_cast<int32_t>(std::strtol(h.id.c_str(), nullptr, 10));
        if (truth.count(id) != 0) ++hit;
      }
      recall_sum += static_cast<double>(hit) / static_cast<double>(top_k);
    }
    const double search_sec =
        std::chrono::duration<double>(Clock::now() - t_search).count();

    std::printf(
        "n=%zu nq=%zu dim=%u metric=%s encoding=%s mode=%s m=%u efc=%u ef=%u "
        "top_k=%u load_s=%.3f qps=%.1f mean_ms=%.5f p50_ms=%.3f p95_ms=%.3f "
        "recall@%u=%.4f "
        "recall@1=%.4f errors=%llu\n",
        n, nq, dim, metric_name.c_str(), encoding_name.c_str(),
        exact ? "exact" : "hnsw", m, ef_construction, ef, top_k, load_sec,
        search_sec > 0 ? static_cast<double>(nq) / search_sec : 0.0, lat.Mean(),
        lat.Pct(50), lat.Pct(95), top_k,
        nq > 0 ? recall_sum / static_cast<double>(nq) : 0.0,
        nq > 0 ? static_cast<double>(first) / static_cast<double>(nq) : 0.0,
        static_cast<unsigned long long>(errors));
    if (self == 0) continue;
    // A copy of the row with the same score is as good.
    size_t missed = 0;
    const size_t step = std::max<size_t>(1, n / self);
    size_t asked = 0;
    for (size_t i = 0; i < n; i += step, ++asked) {
      aster::SearchRequest req;
      req.vector.assign(
          train.begin() + static_cast<std::ptrdiff_t>(i * dim),
          train.begin() + static_cast<std::ptrdiff_t>((i + 1) * dim));
      req.top_k = 1;
      req.ef_search = ef;
      const auto hits = db.Search(req);
      const float own = aster::Score(opt.metric, req.vector, req.vector);
      if (hits.empty() || (hits[0].id != std::to_string(i) &&
                           hits[0].score < own - 1e-5f * (1 + std::abs(own)))) {
        ++missed;
      }
    }
    std::printf("ef=%u self_missed=%zu of=%zu\n", ef, missed, asked);
  }
  return errors == 0 ? 0 : 2;
}
