// What columns cost: loading, disk, and searches that match, filter, sort and
// group, next to the plain vector search.
//   bazel run -c opt //aster/bench:columns_bench -- [rows] [dimension]

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/partitioned_store.h"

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
  const int rows = argc > 1 ? std::atoi(argv[1]) : 100'000;
  const int dimension = argc > 2 ? std::atoi(argv[2]) : 128;
  const auto dir =
      std::filesystem::temp_directory_path() / "aster_columns_bench";
  std::filesystem::remove_all(dir);
  Catalog::Options options;
  options.data_dir = dir.string();
  options.wal_sync = SyncPolicy::kNever;
  PartitionedStore store(Catalog::Open(options).value());
  const ApiHandler api(&store);
  const auto call = [&](const std::string& method, const std::string& path,
                        const std::string& body) {
    HttpRequest request;
    request.method = method;
    request.path = "/v1/collections/" + path;
    request.body = body;
    HttpResponse response = api.Handle(request);
    if (response.status >= 300) {
      std::fprintf(stderr, "%s\n", response.body.c_str());
      std::exit(1);
    }
    return std::move(response.body);
  };
  std::mt19937 rng(1);
  std::normal_distribution<float> normal;
  const auto vector = [&] {
    std::string out = "[";
    for (int i = 0; i < dimension; ++i) {
      if (i > 0) out += ',';
      char text[24];
      std::snprintf(text, sizeof(text), "%.4f",
                    static_cast<double>(normal(rng)));
      out += text;
    }
    return out + "]";
  };
  // Words with a natural distribution.
  const auto text = [&](int words) {
    std::string out;
    for (int i = 0; i < words; ++i) {
      const double u = std::uniform_real_distribution<double>(0, 1)(rng);
      out += (i > 0 ? " w" : "w") +
             std::to_string(static_cast<int>(std::pow(50'000.0, u)));
    }
    return out;
  };
  const std::string vectors = "{\"dimension\":" + std::to_string(dimension);
  const std::string columns =
      R"(,"columns":{"title":{"type":"string","search":true},
      "price":"float","stock":"int","brand":"string","notes":"text"})";
  for (const auto& [name, config] :
       std::vector<std::pair<std::string, std::string>>{
           {"plain", vectors + "}"},
           {"columns", vectors + columns + "}"},
           {"split", vectors + columns + ",\"virtual_nodes\":8}"}}) {
    call("PUT", name, config);
    rng.seed(1);
    const double load = Seconds([&] {
      for (int i = 0; i < rows;) {
        std::string body = "{\"docs\":[";
        for (int k = 0; k < 500 && i < rows; ++k, ++i) {
          if (k > 0) body += ',';
          body +=
              "{\"id\":\"" + std::to_string(i) + "\",\"vector\":" + vector();
          const std::string extra =
              ",\"columns\":{\"title\":\"" + text(8) +
              "\",\"price\":" + std::to_string(rng() % 100'000 / 100) +
              ".99,\"stock\":" + std::to_string(rng() % 1000) +
              ",\"brand\":\"brand " + std::to_string(rng() % 2000) +
              "\",\"notes\":\"" + text(40) + "\"}";
          if (name != "plain") body += extra;
          body += '}';
        }
        call("POST", name + "/docs", body + "]}");
      }
      call("POST", name + "/flush", "");
      call("POST", name + "/compact", "");
    });
    uint64_t bytes = 0;
    for (const auto& file :
         std::filesystem::recursive_directory_iterator(dir)) {
      std::error_code gone;  // files of a merge may vanish meanwhile
      const auto size = file.file_size(gone);
      if (!gone && file.path().string().find("/" + name) != std::string::npos) {
        bytes += size;
      }
    }
    std::printf(
        "%s: %d rows of %d dimensions in %.1f s, %.0f bytes each on disk\n",
        name.c_str(), rows, dimension, load, static_cast<double>(bytes) / rows);
    const auto measure = [&](const char* what,
                             const std::function<std::string()>& body) {
      std::vector<double> times;
      double all = 0;
      while (times.size() < 2000 && all < 2) {
        const std::string request = body();
        times.push_back(
            Seconds([&] { call("POST", name + "/search", request); }));
        all += times.back();
      }
      std::sort(times.begin(), times.end());
      std::printf("  %-34s p50 %7.3f ms  p99 %7.3f ms\n", what,
                  times[times.size() / 2] * 1e3,
                  times[times.size() * 99 / 100] * 1e3);
    };
    const auto near = [&] { return "{\"vector\":" + vector(); };
    measure("vector", [&] { return near() + "}"; });
    if (name == "plain") continue;
    measure("and return all columns",
            [&] { return near() + R"(,"columns":["*"]})"; });
    measure("words", [&] {
      return R"({"match":{"column":"title","text":")" + text(3) + "\"}}";
    });
    measure("vector + words", [&] {
      return near() + R"(,"match":{"column":"title","text":")" + text(3) +
             "\"}}";
    });
    for (const std::string candidates : {"100", "1000", "10000"}) {
      measure(("filter, sort " + candidates).c_str(), [&] {
        return near() + R"(,"refine":{"candidates":)" + candidates +
               R"(,"where":{"price":{"lt":500}},"sort":"price"}})";
      });
    }
    measure("group, sum up 1000", [&] {
      return near() + R"(,"refine":{"candidates":1000,"group_by":"brand",
          "aggregate":{"n":"count","cheapest":{"min":"price"}}}})";
    });
  }
  std::filesystem::remove_all(dir);
}
