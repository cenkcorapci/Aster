// Files that are damaged although their checksums fit, as a faulty writer or
// somebody else's hand would leave them. A checksum catches a bad disk; what
// stands behind it is checked here: whatever the bytes say, opening, searching,
// reading and merging must end with an answer or an error, never outside the
// file. Most useful with the address sanitizer.
//
//   ASTER_DAMAGE_ROUNDS=20000 ASTER_DAMAGE_SEED=7 for a longer run

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "aster/columns/column.h"
#include "aster/core/crc32.h"
#include "aster/db/db.h"
#include "aster/db/db_test_util.h"
#include "aster/index/hnsw_pin.h"

namespace aster {
namespace {

uint64_t FromEnvironment(const char* name, uint64_t otherwise) {
  const char* value = std::getenv(name);
  return value != nullptr ? std::strtoull(value, nullptr, 10) : otherwise;
}

std::string ReadAll(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

void WriteAll(const std::filesystem::path& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

uint32_t WordAt(const std::string& bytes, size_t at) {
  uint32_t word;
  std::memcpy(&word, bytes.data() + at, sizeof(word));
  return word;
}

void PutWord(std::string* bytes, size_t at, uint32_t word) {
  std::memcpy(bytes->data() + at, &word, sizeof(word));
}

// Makes the checksums of a segment file (docs/sstable-format.md) fit again.
void RepairSegment(std::string* bytes) {
  constexpr size_t kHeader = 128, kBlocks = 7, kPrelude = 240, kFooter = 40;
  if (bytes->size() < kPrelude + kFooter) return;
  const size_t footer = bytes->size() - kFooter;
  for (size_t i = 0; i < kBlocks; ++i) {
    const size_t entry = kHeader + i * 16;
    const uint64_t offset =
        WordAt(*bytes, entry) | uint64_t{WordAt(*bytes, entry + 4)} << 32;
    const uint64_t length = WordAt(*bytes, entry + 8);
    if (offset > footer || length > footer - offset) continue;
    PutWord(bytes, footer + i * 4, Crc32(bytes->data() + offset, length));
  }
  PutWord(bytes, footer + kBlocks * 4, Crc32(bytes->data(), kPrelude));
}

// The same for a graph (docs/hnsw-format.md) and for IVF lists.
void RepairGraph(std::string* bytes) {
  constexpr size_t kHeader = 64, kFooter = 16;
  if (bytes->size() < kHeader + kFooter) return;
  const size_t footer = bytes->size() - kFooter;
  PutWord(bytes, 60, Crc32(bytes->data(), 60));
  PutWord(bytes, footer, Crc32(bytes->data() + kHeader, footer - kHeader));
}

void RepairLists(std::string* bytes) {
  if (bytes->size() < 8) return;
  const size_t end = bytes->size() - 4;
  PutWord(bytes, end, Crc32(bytes->data(), end));
}

struct Case {
  const char* name;
  IndexKind index = IndexKind::kHnsw;
  VectorEncoding encoding = VectorEncoding::kFloat32;
  bool columns = false;
};

class DamagedFiles : public ::testing::TestWithParam<Case> {
 protected:
  static constexpr uint32_t kDim = 8;

  std::vector<float> Random() {
    std::normal_distribution<float> normal;
    std::vector<float> v(kDim);
    for (float& x : v) x = normal(rng_);
    return v;
  }

  Row MakeRow(int i) {
    Row row = TestRow("row" + std::to_string(i), Random(), i + 1,
                      i % 3 == 0 ? std::set<std::string>{"a", "b"}
                                 : std::set<std::string>{"b"});
    if (!GetParam().columns) return row;
    AppendField(0, FloatValue(i * 0.5), &row.fields);
    AppendField(1, "word" + std::to_string(i % 7) + " all", &row.fields);
    SparseVector sparse;
    sparse.indices = {uint32_t(i % 5), uint32_t(10 + i % 3)};
    sparse.values = {1.0f, 0.5f};
    AppendField(2, SparseValue(sparse).value(), &row.fields);
    return row;
  }

  // Everything that reads the files.
  void Use(Db& db) {
    SearchRequest request;
    request.vector = Random();
    request.top_k = 5;
    (void)db.TrySearch(request);
    request.tags = {"a"};
    (void)db.TrySearch(request);
    request.fast_tags = true;
    (void)db.TrySearch(request);
    if (GetParam().columns) {
      SearchRequest words;
      words.match = {
          {.column = "body", .text = "word3 all"},
          {.column = "sparse", .indices = {1, 11}, .values = {1.0f, 1.0f}}};
      words.columns = {"price", "body", "sparse"};
      (void)db.TrySearch(words);
    }
    for (int i : {0, 17, 119, 500}) (void)db.Get("row" + std::to_string(i));
    (void)db.Compact();
    (void)db.TrySearch(request);
    (void)db.Get("row40");
  }

  std::mt19937_64 rng_{FromEnvironment("ASTER_DAMAGE_SEED", 1)};
};

TEST_P(DamagedFiles, NeverReadOutsideThemselves) {
  const ScopedDir good, bad;
  Db::Options options;
  options.dimension = kDim;
  options.metric = Metric::kL2;
  options.vector_encoding = GetParam().encoding;
  options.index = GetParam().index;
  options.ivf_params.lists = 6;
  options.hnsw_params.m = 4;
  options.data_dir = good.path();
  options.wal_sync = SyncPolicy::kNever;
  options.background_index_build = false;
  options.idle_compaction_ms = 0;
  if (GetParam().columns) {
    options.columns = {{"price", ColumnType::kFloat},
                       {"body", ColumnType::kText, true},
                       {"sparse", ColumnType::kSparse}};
  }
  {
    auto db = Db::Open(options);
    ASSERT_TRUE(db.ok()) << db.status().message();
    for (int i = 0; i < 120; ++i) {
      ASSERT_TRUE(db.value()->Upsert(MakeRow(i)).ok());
      if (i == 90) ASSERT_TRUE(db.value()->Delete("row17", 1000).ok());
    }
    ASSERT_TRUE(db.value()->Flush().ok());
    ASSERT_TRUE(db.value()->BuildPendingIndexes().ok());
  }
  struct File {
    std::filesystem::path name;
    std::string bytes;
    void (*repair)(std::string*);
  };
  std::vector<File> files;
  for (const auto& f :
       std::filesystem::recursive_directory_iterator(good.path())) {
    const std::string kind = f.path().extension().string();
    const auto repair = kind == ".ast"    ? RepairSegment
                        : kind == ".hnsw" ? RepairGraph
                        : kind == ".ivf"  ? RepairLists
                                          : nullptr;
    if (repair == nullptr) continue;
    files.push_back({std::filesystem::relative(f.path(), good.path()),
                     ReadAll(f.path()), repair});
    // The repair is right when it changes nothing in a good file.
    std::string same = files.back().bytes;
    repair(&same);
    ASSERT_EQ(same, files.back().bytes) << f.path();
  }
  ASSERT_EQ(files.size(), 2u);

  options.data_dir = bad.path();
  constexpr uint32_t kOdd[] = {0,          1,          0x7F,       0xFF,
                               0xFFFF,     0x7FFFFFFF, 0x80000000, 0xFFFFFFFF,
                               0xFFFFFFFE, 0x10000,    0x01000000, 7};
  const uint64_t rounds = FromEnvironment("ASTER_DAMAGE_ROUNDS", 500);
  uint64_t opened = 0;
  for (uint64_t round = 0; round < rounds; ++round) {
    std::filesystem::remove_all(bad.path());
    std::filesystem::copy(good.path(), bad.path(),
                          std::filesystem::copy_options::recursive);
    const File& file = files[rng_() % files.size()];
    std::string bytes = file.bytes;
    // Half of the time in the headers, which decide on everything else.
    const size_t range =
        rng_() % 2 == 0 ? std::min<size_t>(bytes.size(), 256) : bytes.size();
    for (uint64_t n = 1 + rng_() % 3; n > 0; --n) {
      if (rng_() % 2 == 0) {
        bytes[rng_() % range] = static_cast<char>(rng_());
      } else if (range >= 4) {
        PutWord(&bytes, rng_() % (range / 4) * 4,
                kOdd[rng_() % std::size(kOdd)]);
      }
    }
    file.repair(&bytes);
    WriteAll(std::filesystem::path(bad.path()) / file.name, bytes);
    if (file.repair == RepairGraph) {
      (void)HnswUpperLayerPin::FromSerialized(bytes);
      auto layout = HnswUpperLayerPin::ComputeLayout(bytes);
      if (layout.ok()) {
        for (uint32_t node = 0; node < 130; node += 13) {
          (void)HnswReadLayer0Neighbors(bytes, layout.value(), node);
        }
      }
    }
    SCOPED_TRACE("round " + std::to_string(round));
    auto db = Db::Open(options);
    if (!db.ok()) continue;
    ++opened;
    Use(*db.value());
  }
  // Damage to values alone cannot be noticed, so some of them do open.
  EXPECT_GT(opened, rounds / 20);
  EXPECT_LT(opened, rounds);
}

INSTANTIATE_TEST_SUITE_P(
    All, DamagedFiles,
    ::testing::Values(Case{"Graph"},
                      Case{"Int8", IndexKind::kHnsw, VectorEncoding::kInt8Sq},
                      Case{"Binary", IndexKind::kHnsw, VectorEncoding::kBinaryRabitq},
                      Case{"Lists", IndexKind::kIvf},
                      Case{"Columns", IndexKind::kHnsw,
                           VectorEncoding::kFloat16, true}),
    [](const auto& info) { return std::string(info.param.name); });

}  // namespace
}  // namespace aster
