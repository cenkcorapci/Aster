// Changing the number of virtual nodes of a collection while it is in use:
// every step, crashes and failures between them, coordinators that know an old
// layout, and requests at the same time, all compared with what an unsplit
// collection would say.

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/partitioned_store.h"

namespace aster {
namespace {

// Forwards to a store that several PartitionedStores use, as the nodes of a
// cluster use one cluster. It can fail or hold up every call, and remembers
// shapes until CatchUp(), like a node that has not heard of a change.
class Shared : public CollectionStore {
 public:
  using Hook = std::function<Status(const std::string& op,
                                    const std::string& collection)>;

  explicit Shared(CollectionStore* base, bool keep_shapes = false,
                  Hook hook = {})
      : base_(base), keep_shapes_(keep_shapes), hook_(std::move(hook)) {}

  Status CreateCollectionCreated(const std::string& name) override {
    if (auto st = Before("create", name); !st.ok()) return st;
    return base_->CreateCollectionCreated(name);
  }
  Status ConfigureCollection(const CollectionInfo& info) override {
    if (auto st = Before("create", info.name); !st.ok()) return st;
    return base_->ConfigureCollection(info);
  }
  Status CreateCollection(const CollectionInfo& info) override {
    if (auto st = Before("create", info.name); !st.ok()) return st;
    return base_->CreateCollection(info);
  }
  Status CreatePart(const std::string& head,
                    const CollectionInfo& part) override {
    if (auto st = Before("create", part.name); !st.ok()) return st;
    return base_->CreatePart(head, part);
  }
  Result<CollectionInfo> UpdateCollection(
      const std::string& name, const CollectionChanges& changes) override {
    if (auto st = Before("update", name); !st.ok()) return st;
    return base_->UpdateCollection(name, changes);
  }
  Status DropCollection(const std::string& name) override {
    if (auto st = Before("drop", name); !st.ok()) return st;
    return base_->DropCollection(name);
  }
  Status CatchUp() const override {
    if (auto st = Before("catch up", ""); !st.ok()) return st;
    std::lock_guard lock(mu_);
    shapes_.clear();
    return Status::Ok();
  }
  std::vector<CollectionInfo> ListCollections() const override {
    return base_->ListCollections();
  }
  Result<CollectionInfo> Describe(const std::string& name) const override {
    if (auto st = Before("describe", name); !st.ok()) return st;
    return base_->Describe(name);
  }
  Status Write(const std::string& collection, std::vector<Row> rows,
               const WriteOptions& options) override {
    if (auto st = Before(options.raw ? "copy" : "write", collection);
        !st.ok()) {
      return st;
    }
    return base_->Write(collection, std::move(rows), options);
  }
  Status Remove(const std::string& collection, const RowId& id,
                Timestamp timestamp, const WriteOptions& options) override {
    if (auto st = Before("remove", collection); !st.ok()) return st;
    return base_->Remove(collection, id, timestamp, options);
  }
  Result<std::optional<Row>> Read(const std::string& collection,
                                  const RowId& id,
                                  std::optional<Consistency> consistency,
                                  uint32_t layout = 0) const override {
    if (auto st = Before("read", collection); !st.ok()) return st;
    return base_->Read(collection, id, consistency, layout);
  }
  Result<std::vector<SearchHit>> Find(
      const std::string& collection, const SearchRequest& request,
      std::optional<Consistency> consistency) const override {
    if (auto st = Before("find", collection); !st.ok()) return st;
    return base_->Find(collection, request, consistency);
  }
  Status Export(const std::string& collection, uint32_t piece, uint32_t pieces,
                uint32_t layout, const RowSink& sink) const override {
    if (auto st = Before("export", collection); !st.ok()) return st;
    return base_->Export(collection, piece, pieces, layout, sink);
  }
  Status Flush(const std::string& collection,
               CatalogFlushStats* stats = nullptr) override {
    if (auto st = Before("flush", collection); !st.ok()) return st;
    return base_->Flush(collection, stats);
  }
  Status Compact(const std::string& collection) override {
    if (auto st = Before("compact", collection); !st.ok()) return st;
    return base_->Compact(collection);
  }
  Status FlushAll(size_t* flushed) override { return base_->FlushAll(flushed); }
  Result<std::shared_ptr<const CollectionShape>> Shape(
      const std::string& collection) const override {
    if (auto st = Before("shape", collection); !st.ok()) return st;
    std::lock_guard lock(mu_);
    if (const auto it = shapes_.find(collection); it != shapes_.end()) {
      return it->second;
    }
    auto shape = base_->Shape(collection);
    if (shape.ok() && keep_shapes_) shapes_[collection] = shape.value();
    return shape;
  }
  UsageStats Usage() const override { return base_->Usage(); }
  Result<CollectionStats> Statistics(
      const std::string& collection) const override {
    if (auto st = Before("statistics", collection); !st.ok()) return st;
    return base_->Statistics(collection);
  }
  QueryRegistry& queries() const override { return base_->queries(); }

 private:
  Status Before(const std::string& op, const std::string& collection) const {
    // Parts of a layout are written side by side, so the hook must not race.
    std::lock_guard lock(hook_mu_);
    return hook_ ? hook_(op, collection) : Status::Ok();
  }

  CollectionStore* const base_;
  const bool keep_shapes_;
  const Hook hook_;
  mutable std::mutex mu_;
  mutable std::mutex hook_mu_;
  mutable std::map<std::string, std::shared_ptr<const CollectionShape>> shapes_;
};

// What a collection should have: id -> the row, or nothing once deleted.
using Model = std::map<std::string, std::optional<Row>>;

class ResizeTest : public testing::Test {
 protected:
  void SetUp() override {
    dir_ = testing::TempDir() + "/aster_resize_XXXXXX";
    ASSERT_NE(::mkdtemp(dir_.data()), nullptr);
    Open();
  }
  void TearDown() override {
    catalog_.reset();
    std::filesystem::remove_all(dir_);
  }
  void Open() {
    catalog_.reset();
    Catalog::Options options;
    options.data_dir = dir_;
    options.memtable_flush_bytes = 64 << 10;
    auto catalog = Catalog::Open(options);
    ASSERT_TRUE(catalog.ok()) << catalog.status().message();
    catalog_ = std::move(catalog).value();
  }
  // A coordinator on top of the catalog, without a thread of its own.
  std::unique_ptr<PartitionedStore> Store(
      bool keep_shapes = false, Shared::Hook hook = {},
      std::function<bool(const std::string&, int)> before_step = {}) {
    PartitionedStore::Options options;
    options.background = false;
    options.before_step = std::move(before_step);
    return std::make_unique<PartitionedStore>(
        std::make_unique<Shared>(catalog_.get(), keep_shapes, std::move(hook)),
        options);
  }
  static CollectionInfo Info(const std::string& name, uint32_t nodes) {
    CollectionInfo info;
    info.name = name;
    info.dimension = 2;
    info.metric = Metric::kL2;
    info.index = IndexKind::kFlat;
    info.virtual_nodes = nodes;
    return info;
  }
  Timestamp Tick() { return ++clock_; }
  Row MakeRow(const std::string& id) {
    Row row;
    row.id = id;
    row.timestamp = Tick();
    row.vector = {static_cast<float>(std::hash<std::string>()(id) % 1000),
                  static_cast<float>(row.timestamp)};
    row.metadata = "m" + std::to_string(row.timestamp);
    return row;
  }
  void Put(CollectionStore& store, const std::string& id, Model* model,
           const std::string& collection = "c") {
    Row row = MakeRow(id);
    const Status st = store.Write(collection, {row}, {});
    ASSERT_TRUE(st.ok()) << id << ": " << st.message();
    (*model)[id] = std::move(row);
  }
  void Delete(CollectionStore& store, const std::string& id, Model* model,
              const std::string& collection = "c") {
    const Status st = store.Remove(collection, id, Tick(), {});
    ASSERT_TRUE(st.ok()) << id << ": " << st.message();
    (*model)[id] = std::nullopt;
  }
  void Fill(CollectionStore& store, int rows, Model* model,
            const std::string& collection = "c") {
    std::vector<Row> batch;
    for (int i = 0; i < rows; ++i) {
      batch.push_back(MakeRow("r" + std::to_string(i)));
      (*model)[batch.back().id] = batch.back();
    }
    ASSERT_TRUE(store.Write(collection, batch, {}).ok());
  }
  // Reads of every row and a search for all of them say what the model says.
  static void Check(const CollectionStore& store, const Model& model,
                    const std::string& what,
                    const std::string& collection = "c") {
    std::set<std::string> live;
    for (const auto& [id, row] : model) {
      const auto read = store.Read(collection, id, std::nullopt);
      ASSERT_TRUE(read.ok()) << what << ' ' << id << read.status().message();
      ASSERT_EQ(read.value().has_value(), row.has_value()) << what << ' ' << id;
      if (!row) continue;
      live.insert(id);
      EXPECT_EQ(read.value()->timestamp, row->timestamp) << what << ' ' << id;
      EXPECT_EQ(read.value()->vector, row->vector) << what << ' ' << id;
      EXPECT_EQ(read.value()->metadata, row->metadata) << what << ' ' << id;
    }
    SearchRequest request;
    request.vector = {0, 0};
    request.top_k = static_cast<uint32_t>(model.size() + 10);
    const auto hits = store.Find(collection, request, std::nullopt);
    ASSERT_TRUE(hits.ok()) << what << hits.status().message();
    std::set<std::string> found;
    for (const SearchHit& hit : hits.value()) {
      EXPECT_TRUE(found.insert(hit.id).second) << what << " twice: " << hit.id;
    }
    EXPECT_EQ(found, live) << what;
  }
  // The names of the collections below, parts included.
  std::set<std::string> Names() const {
    std::set<std::string> names;
    for (const CollectionInfo& info : catalog_->ListCollections()) {
      names.insert(info.name);
    }
    return names;
  }
  // Every live row is in one part of the layout in use, and nowhere else.
  void CheckPlaces(const Model& model, uint32_t nodes,
                   const std::string& collection = "c") {
    const CollectionInfo head = catalog_->Describe(collection).value();
    EXPECT_EQ(head.resize_phase, ResizePhase::kStable);
    EXPECT_EQ(head.virtual_nodes, nodes);
    EXPECT_EQ(head.next_nodes, 0u);
    EXPECT_TRUE(head.next_epoch.empty());
    std::set<std::string> parts;
    for (const std::string& name : Names()) {
      if (name.rfind(collection + "~", 0) == 0) parts.insert(name);
    }
    if (head.epoch.empty()) {
      EXPECT_TRUE(parts.empty());
      parts.insert(collection);
    } else {
      EXPECT_EQ(parts.size(), nodes);
      for (const std::string& part : parts) {
        EXPECT_EQ(part.rfind(collection + "~" + head.epoch + "~", 0), 0u);
        const CollectionInfo info = catalog_->Describe(part).value();
        EXPECT_EQ(info.resize_phase, ResizePhase::kStable) << part;
        EXPECT_EQ(info.virtual_nodes, nodes) << part;
        EXPECT_LE(info.layout, head.layout) << part;
      }
      // The head has nothing any more.
      for (const auto& [id, row] : model) {
        EXPECT_FALSE(catalog_->Get(collection, id).value().has_value()) << id;
      }
    }
    for (const auto& [id, row] : model) {
      int holders = 0;
      for (const std::string& part : parts) {
        const auto got = catalog_->Get(part, id);
        ASSERT_TRUE(got.ok());
        if (!got.value()) continue;
        ++holders;
        ASSERT_TRUE(row.has_value()) << id << " is in " << part;
        EXPECT_EQ(got.value()->timestamp, row->timestamp) << id;
      }
      EXPECT_EQ(holders, row ? 1 : 0) << id;
    }
  }
  static Status Resize(CollectionStore& store, uint32_t nodes,
                       const std::string& collection = "c") {
    CollectionChanges changes;
    changes.virtual_nodes = nodes;
    return store.UpdateCollection(collection, changes).status();
  }

  std::string dir_;
  std::unique_ptr<Catalog> catalog_;
  Timestamp clock_ = 1000;
};

TEST_F(ResizeTest, GrowsShrinksAndGoesBackToOne) {
  auto store = Store();
  ASSERT_TRUE(store->CreateCollection(Info("c", 1)).ok());
  Model model;
  Fill(*store, 300, &model);
  for (int i = 0; i < 300; i += 7)
    Delete(*store, "r" + std::to_string(i), &model);
  uint32_t generation = 1;
  bool unsplit = true;
  for (const uint32_t nodes : {4u, 3u, 1u, 2u, 1u, 64u}) {
    const auto begun = [&] {
      CollectionChanges changes;
      changes.virtual_nodes = nodes;
      return store->UpdateCollection("c", changes);
    }();
    ASSERT_TRUE(begun.ok()) << begun.status().message();
    // The call returns once the change has begun.
    EXPECT_EQ(begun.value().resize_phase, ResizePhase::kCopying);
    EXPECT_EQ(begun.value().next_nodes, nodes);
    EXPECT_EQ(begun.value().layout, generation + 1);
    Check(*store, model, "begun");
    Put(*store, "new" + std::to_string(nodes), &model);
    ASSERT_TRUE(store->Work().ok());
    generation += unsplit ? 5 : 4;
    unsplit = false;
    EXPECT_EQ(store->Describe("c").value().layout, generation);
    Check(*store, model, "done");
    CheckPlaces(model, nodes);
    // Nothing is left of the old layout, and a second pass finds nothing to
    // do.
    EXPECT_EQ(Names().size(), nodes + 1u);
    ASSERT_TRUE(store->Work().ok());
    EXPECT_EQ(Names().size(), nodes + 1u);
    Put(*store, "after" + std::to_string(nodes), &model);
    Delete(*store, "new" + std::to_string(nodes), &model);
    // The same number again changes nothing.
    ASSERT_TRUE(Resize(*store, nodes).ok());
    EXPECT_EQ(store->Describe("c").value().layout, generation);
  }
  // After a restart too.
  store.reset();
  Open();
  store = Store();
  Check(*store, model, "reopened");
  CheckPlaces(model, 64);
  EXPECT_EQ(store->ListCollections().size(), 1u);
  EXPECT_EQ(store->Statistics("c").value().vectors_estimate >= 1, true);
  EXPECT_EQ(store->Usage().collections, 1u);
}

TEST_F(ResizeTest, RefusesWhatItCannotDo) {
  auto store = Store();
  ASSERT_TRUE(store->CreateCollection(Info("c", 2)).ok());
  EXPECT_EQ(Resize(*store, 0).code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(Resize(*store, 65).code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(Resize(*store, 3, "nothing").code(), StatusCode::kNotFound);
  const std::string part = *Names().rbegin();
  ASSERT_NE(part.find('~'), std::string::npos);
  EXPECT_EQ(Resize(*store, 3, part).code(), StatusCode::kNotFound);
  ASSERT_TRUE(store->CreateCollectionCreated("later").ok());
  EXPECT_EQ(Resize(*store, 3, "later").code(), StatusCode::kUnavailable);
  // Users cannot set what only the steps of a change may.
  CollectionChanges changes;
  changes.layout = 9;
  changes.epoch = "x";
  changes.next_nodes = 5;
  changes.next_epoch = "y";
  changes.resize_phase = ResizePhase::kSwitched;
  changes.expected_layout = 7;
  changes.ttl_seconds = 60;
  const auto updated = store->UpdateCollection("c", changes);
  ASSERT_TRUE(updated.ok()) << updated.status().message();
  EXPECT_EQ(updated.value().layout, 1u);
  EXPECT_EQ(updated.value().next_nodes, 0u);
  EXPECT_EQ(updated.value().resize_phase, ResizePhase::kStable);
  EXPECT_EQ(updated.value().ttl_seconds, 60u);
  EXPECT_EQ(
      store->Export("c", 0, 1, 0, [](std::vector<Row>) { return Status::Ok(); })
          .code(),
      StatusCode::kInvalidArgument);
  // Parts are nobody's business.
  EXPECT_EQ(store->Write(part, {}, {}).code(), StatusCode::kNotFound);
  EXPECT_EQ(store->Remove(part, "x", 1, {}).code(), StatusCode::kNotFound);
  EXPECT_EQ(store->Read(part, "x", std::nullopt).status().code(),
            StatusCode::kNotFound);
  EXPECT_EQ(store->Find(part, {}, std::nullopt).status().code(),
            StatusCode::kNotFound);
  EXPECT_EQ(store->Flush(part).code(), StatusCode::kNotFound);
  EXPECT_EQ(store->Compact(part).code(), StatusCode::kNotFound);
  EXPECT_EQ(store->Statistics(part).status().code(), StatusCode::kNotFound);
}

// A crash before every step, in every kind of change: the next process goes on
// from what the head says, and requests are right at every point.
class CrashTest
    : public ResizeTest,
      public testing::WithParamInterface<std::tuple<uint32_t, uint32_t, int>> {
};

TEST_P(CrashTest, GoesOnAfterACrashBeforeAnyStep) {
  const auto [from, to, step] = GetParam();
  if (from == to) GTEST_SKIP() << "nothing to change";
  Model model;
  {
    auto store = Store();
    ASSERT_TRUE(store->CreateCollection(Info("c", from)).ok());
    Fill(*store, 120, &model);
    for (int i = 0; i < 120; i += 5) {
      Delete(*store, "r" + std::to_string(i), &model);
    }
  }
  int last = 0;
  {
    auto store =
        Store(false, {}, [&, step = step](const std::string& name, int at) {
          EXPECT_EQ(name, "c");
          last = at;
          return at != step;
        });
    ASSERT_TRUE(Resize(*store, to).ok());
    EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
    EXPECT_EQ(last, step);
    Check(*store, model, "paused");
    // Everything works meanwhile.
    Put(*store, "r1", &model);
    Put(*store, "fresh", &model);
    Delete(*store, "r2", &model);
    std::vector<Row> batch;
    for (int i = 0; i < 40; ++i) {
      batch.push_back(MakeRow("b" + std::to_string(i)));
      model[batch.back().id] = batch.back();
    }
    ASSERT_TRUE(store->Write("c", batch, {}).ok());
    ASSERT_TRUE(store->Flush("c").ok());
    ASSERT_TRUE(store->Compact("c").ok());
    EXPECT_GE(store->Statistics("c").value().vectors_estimate,
              static_cast<size_t>(std::count_if(
                  model.begin(), model.end(),
                  [](const auto& entry) { return entry.second.has_value(); })));
    Check(*store, model, "written");
    const CollectionInfo info = store->Describe("c").value();
    EXPECT_EQ(store->ListCollections().size(), 1u);
    if (step <= 6) {
      EXPECT_EQ(info.next_nodes, to);
      // A second change has to wait.
      EXPECT_EQ(Resize(*store, to == 5 ? 6 : 5).code(), StatusCode::kAborted);
      EXPECT_TRUE(Resize(*store, to).ok());
    } else {
      EXPECT_EQ(info.resize_phase, ResizePhase::kTidying);
      EXPECT_EQ(info.virtual_nodes, to);
      EXPECT_EQ(Resize(*store, from).code(), StatusCode::kAborted);
      EXPECT_TRUE(Resize(*store, to).ok());
    }
    if (step == 5 || step == 6) {
      EXPECT_EQ(Resize(*store, from).code(), StatusCode::kAborted);
    }
  }
  Open();
  auto store = Store();
  Check(*store, model, "reopened");
  Put(*store, "r3", &model);
  ASSERT_TRUE(store->Work().ok());
  Check(*store, model, "done");
  CheckPlaces(model, to);
  EXPECT_EQ(Names().size(), to + 1u);
}

INSTANTIATE_TEST_SUITE_P(
    Steps, CrashTest,
    testing::Combine(testing::Values(1u, 3u), testing::Values(1u, 2u, 4u),
                     testing::Range(1, 11)),
    [](const testing::TestParamInfo<CrashTest::ParamType>& info) {
      return "From" + std::to_string(std::get<0>(info.param)) + "To" +
             std::to_string(std::get<1>(info.param)) + "Step" +
             std::to_string(std::get<2>(info.param));
    });

// Every call to the store below fails once, wherever a change is.
TEST_F(ResizeTest, GoesOnAfterAnyFailure) {
  for (const auto& [from, to] :
       {std::pair{1u, 3u}, std::pair{3u, 2u}, std::pair{2u, 1u}}) {
    int calls = 0;
    for (int fail_at = 0; fail_at <= calls; ++fail_at) {
      const std::string name =
          "f" + std::to_string(from) + "x" + std::to_string(fail_at);
      Model model;
      {
        auto store = Store();
        ASSERT_TRUE(store->CreateCollection(Info(name, from)).ok());
        Fill(*store, 40, &model, name);
        Delete(*store, "r7", &model, name);
        ASSERT_TRUE(Resize(*store, to, name).ok());
      }
      int count = 0;
      auto store = Store(false, [&](const std::string&, const std::string&) {
        return ++count == fail_at ? Status::IoError("injected") : Status::Ok();
      });
      const Status first = store->Work();
      if (fail_at == 0) {
        ASSERT_TRUE(first.ok()) << first.message();
        calls = count;  // so many calls can fail
        ASSERT_GT(calls, 10);
      }
      Check(*store, model, "after the failure", name);
      Status st = first;
      for (int pass = 0; pass < 3 && !st.ok(); ++pass) st = store->Work();
      ASSERT_TRUE(st.ok()) << fail_at << ' ' << st.message();
      Check(*store, model, "done", name);
      CheckPlaces(model, to, name);
      ASSERT_TRUE(store->DropCollection(name).ok());
      ASSERT_TRUE(store->Work().ok());
      EXPECT_TRUE(Names().empty()) << fail_at;
    }
  }
}

// Requests fail when the store below does, and say so.
TEST_F(ResizeTest, RequestsPassFailuresOn) {
  for (int phase = 0; phase < 4; ++phase) {
    const std::string name = "p" + std::to_string(phase);
    Model model;
    {
      // Stops in every phase of the change in turn.
      const int stop_at[] = {0, 3, 5, 8};
      auto store = Store(false, {}, [&](const std::string&, int step) {
        return step != stop_at[phase];
      });
      ASSERT_TRUE(store->CreateCollection(Info(name, 2)).ok());
      Fill(*store, 30, &model, name);
      if (phase > 0) {
        ASSERT_TRUE(Resize(*store, 3, name).ok());
        EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
      }
    }
    const std::vector<std::function<Status(CollectionStore&)>> requests = {
        [&](CollectionStore& store) {
          return store.Write(name, {MakeRow("r1")}, {});
        },
        [&](CollectionStore& store) {
          return store.Write(name, {MakeRow("r1"), MakeRow("r2"), MakeRow("x")},
                             {});
        },
        [&](CollectionStore& store) {
          return store.Remove(name, "r3", Tick(), {});
        },
        [&](CollectionStore& store) {
          return store.Read(name, "r4", std::nullopt).status();
        },
        [&](CollectionStore& store) {
          SearchRequest request;
          request.like = "r5";
          return store.Find(name, request, std::nullopt).status();
        },
        [&](CollectionStore& store) { return store.Flush(name); },
        [&](CollectionStore& store) { return store.Compact(name); },
        [&](CollectionStore& store) { return store.Statistics(name).status(); },
        [&](CollectionStore& store) {
          CollectionChanges changes;
          changes.ttl_seconds = 0;
          return store.UpdateCollection(name, changes).status();
        },
        [&](CollectionStore& store) { return Resize(store, 3, name); },
        [&](CollectionStore& store) { return Resize(store, 2, name); },
    };
    for (const auto& request : requests) {
      int calls = 0;
      for (int fail_at = 0; fail_at <= calls; ++fail_at) {
        int count = 0;
        auto store = Store(false, [&](const std::string&, const std::string&) {
          return ++count == fail_at ? Status::IoError("injected")
                                    : Status::Ok();
        });
        const Status st = request(*store);
        if (fail_at == 0) calls = count;
        if (!st.ok()) {
          EXPECT_TRUE(st.code() == StatusCode::kIoError ||
                      st.code() == StatusCode::kAborted)
              << st.message();
        }
      }
    }
    auto store = Store();
    EXPECT_TRUE(store->Read(name, "r9", std::nullopt).value().has_value());
  }
}

// Coordinators that still have the shape of any earlier step, at every step.
TEST_F(ResizeTest, OutdatedCoordinatorsAreSentToTheHead) {
  for (const auto& [from, to] :
       {std::pair{1u, 3u}, std::pair{3u, 2u}, std::pair{2u, 1u}}) {
    const std::string name = "s" + std::to_string(from);
    Model model;
    int stop = 0;
    auto worker = Store(
        false, {}, [&](const std::string&, int step) { return step != stop; });
    ASSERT_TRUE(worker->CreateCollection(Info(name, from)).ok());
    Fill(*worker, 60, &model, name);
    // One coordinator that learned the shape before each step, and uses it
    // until a part refuses.
    std::vector<std::unique_ptr<PartitionedStore>> outdated;
    const auto remember = [&] {
      outdated.push_back(Store(/*keep_shapes=*/true));
      Check(*outdated.back(), model, "remembered", name);
    };
    const auto use = [&](const std::string& when) {
      int n = 0;
      for (const auto& store : outdated) {
        const std::string tag = when + "." + std::to_string(n++);
        Check(*store, model, tag, name);
        Put(*store, "w" + tag, &model, name);
        Put(*store, "r" + std::to_string(n), &model, name);
        Delete(*store, "r" + std::to_string(20 + n), &model, name);
        Put(*store, "r" + std::to_string(20 + n), &model, name);
        Delete(*store, "r" + std::to_string(40 + n), &model, name);
        // What one wrote, all the others see, whatever they believe.
        Check(*outdated.front(), model, tag + " first", name);
        Check(*worker, model, tag + " worker", name);
        // And forgets again what it learned.
        ASSERT_TRUE(store->CatchUp().ok());
      }
    };
    remember();
    ASSERT_TRUE(Resize(*worker, to, name).ok());
    for (stop = 1; stop <= 10; ++stop) {
      EXPECT_EQ(worker->Work().code(), StatusCode::kCancelled);
      // Twice: with the shape from before, and with the one learned since.
      use("step" + std::to_string(stop));
      use("again" + std::to_string(stop));
      remember();
    }
    stop = 0;
    ASSERT_TRUE(worker->Work().ok());
    use("done");
    CheckPlaces(model, to, name);
  }
}

// A coordinator that keeps the shape through a whole change and into the next
// one.
TEST_F(ResizeTest, AShapeFromTwoChangesAgoIsRefused) {
  auto worker = Store();
  auto outdated = Store(/*keep_shapes=*/true);
  ASSERT_TRUE(worker->CreateCollection(Info("c", 2)).ok());
  Model model;
  Fill(*worker, 50, &model);
  Check(*outdated, model, "before");
  for (const uint32_t nodes : {3u, 2u, 5u}) {
    ASSERT_TRUE(Resize(*worker, nodes).ok());
    ASSERT_TRUE(worker->Work().ok());
  }
  Put(*worker, "r1", &model);
  Delete(*worker, "r2", &model);
  Check(*outdated, model, "after");
  Put(*outdated, "r3", &model);
  CheckPlaces(model, 5);
}

TEST_F(ResizeTest, CancelLeavesTheOldPartsAsTheyWere) {
  for (const uint32_t from : {1u, 3u}) {
    for (const int stop : {1, 2, 3, 4}) {
      const std::string name =
          "c" + std::to_string(from) + "s" + std::to_string(stop);
      int pause = stop;
      auto store = Store(false, {}, [&](const std::string&, int step) {
        return step != pause;
      });
      auto outdated = Store(/*keep_shapes=*/true);
      Model model;
      ASSERT_TRUE(store->CreateCollection(Info(name, from)).ok());
      Fill(*store, 50, &model, name);
      const std::set<std::string> before = Names();
      ASSERT_TRUE(Resize(*store, 5, name).ok());
      EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
      Put(*store, "during", &model, name);
      Check(*outdated, model, "copying", name);  // learns that it copies
      // Back to where it was.
      ASSERT_TRUE(Resize(*store, from, name).ok());
      const CollectionInfo info = store->Describe(name).value();
      EXPECT_EQ(info.resize_phase, ResizePhase::kStable);
      EXPECT_EQ(info.virtual_nodes, from);
      EXPECT_EQ(info.next_nodes, 0u);
      EXPECT_EQ(Names(), before);
      // Who still believes in the change does no harm.
      Put(*outdated, "late", &model, name);
      Delete(*outdated, "r1", &model, name);
      pause = 0;
      ASSERT_TRUE(store->Work().ok());
      ASSERT_TRUE(outdated->Work().ok());
      EXPECT_EQ(Names(), before);
      Check(*store, model, "cancelled", name);
      Check(*outdated, model, "cancelled", name);
      CheckPlaces(model, from, name);
      // And a new one works.
      ASSERT_TRUE(Resize(*store, 2, name).ok());
      ASSERT_TRUE(store->Work().ok());
      CheckPlaces(model, 2, name);
      ASSERT_TRUE(Resize(*store, from, name).ok());
      ASSERT_TRUE(store->Work().ok());
      CheckPlaces(model, from, name);
    }
  }
}

// A row is exported, then deleted or replaced, and its copy arrives after all
// of that, also after the new part has merged its files.
TEST_F(ResizeTest, CopiesThatArriveLateDoNotBringRowsBack) {
  auto store = Store();
  ASSERT_TRUE(store->CreateCollection(Info("c", 1)).ok());
  Model model;
  Fill(*store, 40, &model);
  // Deleted long ago: a write with an older timestamp must not bring it back
  // in either layout.
  Delete(*store, "r0", &model);
  const Timestamp old = 5;
  // Expires at once, and in an hour.
  Row expired = MakeRow("expired");
  expired.expires_at = 1;
  ASSERT_TRUE(store->Write("c", {expired}, {}).ok());
  model["expired"] = std::nullopt;
  Row lasting = MakeRow("lasting");
  lasting.expires_at =
      static_cast<Timestamp>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count()) +
      3'600'000'000;
  ASSERT_TRUE(store->Write("c", {lasting}, {}).ok());
  model["lasting"] = lasting;

  bool held = false;
  auto worker = Store(false, [&](const std::string& op, const std::string&) {
    if (op != "copy" || held) return Status::Ok();
    held = true;
    // The first rows are on their way. Meanwhile:
    Delete(*store, "r1", &model);
    Put(*store, "r2", &model);
    Row late = MakeRow("r0");
    late.timestamp = old;
    EXPECT_TRUE(store->Write("c", {late}, {}).ok());
    Row shorter = MakeRow("r3");
    shorter.expires_at = 1;
    EXPECT_TRUE(store->Write("c", {shorter}, {}).ok());
    model["r3"] = std::nullopt;
    // Merges of the new parts must keep these deletes.
    EXPECT_TRUE(store->Flush("c").ok());
    EXPECT_TRUE(store->Compact("c").ok());
    return Status::Ok();
  });
  ASSERT_TRUE(Resize(*worker, 3).ok());
  ASSERT_TRUE(worker->Work().ok());
  EXPECT_TRUE(held);
  Check(*store, model, "done");
  CheckPlaces(model, 3);
  EXPECT_EQ(store->Read("c", "lasting", std::nullopt).value()->expires_at,
            lasting.expires_at);
  // From now on the parts forget deletes again.
  ASSERT_TRUE(store->Compact("c").ok());
  Check(*store, model, "compacted");
  // A copy that is still on its way now is refused: its row could be one
  // whose delete is forgotten.
  const std::string part = *Names().rbegin();
  WriteOptions raw;
  raw.raw = true;
  raw.layout = 2;  // of the copying phase
  EXPECT_EQ(catalog_->Write(part, {MakeRow("r1")}, raw).code(),
            StatusCode::kAborted);
}

TEST_F(ResizeTest, LateExportCannotCopyCleanupTombstones) {
  auto store = Store();
  ASSERT_TRUE(store->CreateCollection(Info("c", 1)).ok());
  Model model;
  Fill(*store, 20, &model);
  ASSERT_TRUE(Resize(*store, 3).ok());
  const uint32_t copying = catalog_->Describe("c").value().layout;
  ASSERT_TRUE(store->Work().ok());
  const auto late = catalog_->Export("c", 0, 1, copying, [](std::vector<Row>) {
    ADD_FAILURE() << "an obsolete export must not emit rows";
    return Status::Ok();
  });
  EXPECT_EQ(late.code(), StatusCode::kAborted);
  Check(*store, model, "after cleanup");
}

TEST_F(ResizeTest, LimitsHoldBeforeAndAfter) {
  auto store = Store();
  CollectionInfo info = Info("c", 1);
  info.resource_limits.max_vectors = 60;
  ASSERT_TRUE(store->CreateCollection(info).ok());
  Model model;
  Fill(*store, 60, &model);
  EXPECT_EQ(store->Write("c", {MakeRow("more")}, {}).code(),
            StatusCode::kResourceExhausted);
  // The copy is not held up by the limit of the new parts, which is the share
  // of each.
  for (const uint32_t nodes : {4u, 2u, 1u}) {
    ASSERT_TRUE(Resize(*store, nodes).ok());
    ASSERT_TRUE(store->Work().ok());
    Check(*store, model, "resized");
    CheckPlaces(model, nodes);
    int refused = 0;
    for (int i = 0; i < 40; ++i) {
      const Status st =
          store->Write("c", {MakeRow("more" + std::to_string(i))}, {});
      if (st.ok()) continue;
      EXPECT_EQ(st.code(), StatusCode::kResourceExhausted);
      ++refused;
    }
    // Parts take a tenth more than their share, so a few may fit.
    EXPECT_GT(refused, 25) << nodes;
    for (int i = 0; i < 40; ++i) {
      ASSERT_TRUE(
          store->Remove("c", "more" + std::to_string(i), Tick(), {}).ok());
    }
    ASSERT_TRUE(store->Compact("c").ok());
  }
}

TEST_F(ResizeTest, SettingsReachBothLayouts) {
  int stop = 3;
  auto store = Store(
      false, {}, [&](const std::string&, int step) { return step != stop; });
  ASSERT_TRUE(store->CreateCollection(Info("c", 2)).ok());
  CollectionChanges both;
  both.virtual_nodes = 3;
  both.ttl_seconds = 77;
  const auto begun = store->UpdateCollection("c", both);
  ASSERT_TRUE(begun.ok());
  EXPECT_EQ(begun.value().next_nodes, 3u);
  EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
  CollectionChanges changes;
  changes.max_vectors = 1000;
  ASSERT_TRUE(store->UpdateCollection("c", changes).ok());
  EXPECT_EQ(Names().size(), 6u);
  for (const std::string& name : Names()) {
    const CollectionInfo info = catalog_->Describe(name).value();
    EXPECT_EQ(info.ttl_seconds, 77u) << name;
    EXPECT_EQ(info.resource_limits.max_vectors, 1000u) << name;
  }
  stop = 0;
  ASSERT_TRUE(store->Work().ok());
  EXPECT_EQ(Names().size(), 4u);
  // A drop takes the parts of both layouts with it.
  stop = 3;
  ASSERT_TRUE(Resize(*store, 2).ok());
  EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
  EXPECT_EQ(Names().size(), 6u);
  ASSERT_TRUE(store->DropCollection("c").ok());
  EXPECT_TRUE(Names().empty());
  EXPECT_TRUE(store->Work().ok());
}

// Parts that a crash left without a head that names them go; those of a
// layout that the head names are made by whoever needs them.
TEST_F(ResizeTest, PartsAreMadeAndRemovedAsTheHeadSays) {
  auto store = Store();
  ASSERT_TRUE(store->CreateCollection(Info("c", 3)).ok());
  Model model;
  Fill(*store, 30, &model);
  const std::set<std::string> before = Names();
  // The head of a collection is gone, its parts are not; a part of another
  // epoch; and a part that was never made.
  ASSERT_TRUE(catalog_->CreateCollection(Info("gone~abc~0", 1)).ok());
  ASSERT_TRUE(catalog_->CreateCollection(Info("c~abc~1", 1)).ok());
  const std::string lost = *before.rbegin();
  ASSERT_TRUE(catalog_->DropCollection(lost).ok());
  ASSERT_TRUE(store->Work().ok());
  std::set<std::string> without = before;
  without.erase(lost);
  EXPECT_EQ(Names(), without);
  // Its rows are gone with it; all others are there, and it takes new ones.
  for (auto& [id, row] : model) {
    if (!store->Read("c", id, std::nullopt).value()) row = std::nullopt;
  }
  EXPECT_EQ(Names(), before);
  for (int i = 0; i < 30; ++i) Put(*store, "n" + std::to_string(i), &model);
  Check(*store, model, "made again");
  // Somebody who knows a layout that is gone gets no part made for it.
  auto outdated = Store(/*keep_shapes=*/true);
  Check(*outdated, model, "learned");
  ASSERT_TRUE(Resize(*store, 2).ok());
  ASSERT_TRUE(store->Work().ok());
  Put(*outdated, "late", &model);
  Check(*outdated, model, "moved on");
  CheckPlaces(model, 2);
  EXPECT_EQ(Names().size(), 3u);
}

// Clients write, delete, read and search through three coordinators while the
// number of parts changes again and again. Each client has rows of its own,
// so that it knows what every answer must be.
TEST_F(ResizeTest, RequestsDuringChangesSeeWhatTheyShould) {
  PartitionedStore::Options background;
  background.poll_ms = 5;
  PartitionedStore worker(std::make_unique<Shared>(catalog_.get()), background);
  auto second = Store(/*keep_shapes=*/true);
  auto third = Store(/*keep_shapes=*/true);
  CollectionStore* const stores[] = {&worker, second.get(), third.get()};
  ASSERT_TRUE(worker.CreateCollection(Info("c", 1)).ok());
  std::atomic<bool> done{false};
  std::atomic<Timestamp> clock{1000};
  std::atomic<int> operations{0};
  constexpr int kClients = 4;
  std::vector<Model> models(kClients);
  std::vector<std::thread> clients;
  // Stops the clients and waits for them on every way out of the test.
  struct Joiner {
    std::atomic<bool>& done;
    std::vector<std::thread>& threads;
    ~Joiner() {
      done = true;
      for (std::thread& thread : threads) {
        if (thread.joinable()) thread.join();
      }
    }
  } joiner{done, clients};
  // A failed expectation in a client ends every client; the test reports it.
  const auto fail = [&](const std::string& what) {
    ADD_FAILURE() << what;
    done = true;
  };
  for (int client = 0; client < kClients; ++client) {
    clients.emplace_back([&, client] {
      std::mt19937 rng(static_cast<uint32_t>(client));
      Model& model = models[static_cast<size_t>(client)];
      const float x = static_cast<float>(client * 1000);
      while (!done) {
        CollectionStore& store = *stores[rng() % 3];
        const std::string id =
            "c" + std::to_string(client) + "-" + std::to_string(rng() % 50);
        const Timestamp now = ++clock;
        ++operations;
        switch (rng() % 5) {
          case 0:
          case 1: {
            Row row;
            row.id = id;
            row.timestamp = now;
            row.vector = {x, 0};
            const Status st = store.Write("c", {row}, {});
            if (!st.ok()) return fail("write " + id + ": " + st.message());
            model[id] = std::move(row);
            break;
          }
          case 2: {
            const Status st = store.Remove("c", id, now, {});
            if (!st.ok()) return fail("remove " + id + ": " + st.message());
            model[id] = std::nullopt;
            break;
          }
          case 3: {
            const auto read = store.Read("c", id, std::nullopt);
            if (!read.ok())
              return fail("read " + id + ": " + read.status().message());
            const auto it = model.find(id);
            const bool live = it != model.end() && it->second.has_value();
            if (read.value().has_value() != live) {
              return fail("read " + id + " says " +
                          std::to_string(read.value().has_value()));
            }
            if (live && read.value()->timestamp != it->second->timestamp) {
              return fail("timestamp of " + id);
            }
            break;
          }
          default: {
            // The nearest rows are this client's own, each once.
            SearchRequest request;
            request.vector = {x, 0};
            request.top_k = 60;
            const auto hits = store.Find("c", request, std::nullopt);
            if (!hits.ok()) return fail("find: " + hits.status().message());
            std::set<std::string> found, live;
            const std::string mine = "c" + std::to_string(client) + "-";
            for (const SearchHit& hit : hits.value()) {
              if (hit.id.rfind(mine, 0) != 0) continue;
              if (!found.insert(hit.id).second) {
                return fail("twice in a search: " + hit.id);
              }
            }
            for (const auto& [row_id, row] : model) {
              if (row) live.insert(row_id);
            }
            if (found != live) return fail("search of client " + mine);
          }
        }
      }
    });
  }
  const auto stable = [&] {
    return worker.Describe("c").value().resize_phase == ResizePhase::kStable;
  };
  for (const uint32_t nodes : {3u, 1u, 4u, 2u, 5u, 1u, 2u}) {
    const int before = operations;
    ASSERT_TRUE(Resize(*stores[nodes % 3], nodes).ok());
    const auto end =
        std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!stable() && std::chrono::steady_clock::now() < end) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(stable());
    EXPECT_EQ(worker.Describe("c").value().virtual_nodes, nodes);
    // Some requests in the new layout too.
    while (operations < before + 200) std::this_thread::yield();
  }
  done = true;
  for (std::thread& client : clients) client.join();
  Model all;
  for (const Model& model : models) all.insert(model.begin(), model.end());
  for (const CollectionStore* store : stores) Check(*store, all, "end");
  CheckPlaces(all, 2);
}

TEST_F(ResizeTest, HttpApi) {
  int stop = 3;
  auto store = Store(
      false, {}, [&](const std::string&, int step) { return step != stop; });
  const ApiHandler api(store.get());
  const auto call = [&](const std::string& method, const std::string& path,
                        const std::string& body = "") {
    HttpRequest request;
    request.method = method;
    request.path = "/v1/collections/" + path;
    request.body = body;
    return api.Handle(request);
  };
  const auto has = [](const HttpResponse& response, const std::string& text) {
    return response.body.find(text) != std::string::npos;
  };
  ASSERT_EQ(call("PUT", "c", R"({"dimension":1,"metric":"l2"})").status, 201);
  for (int i = 0; i < 20; ++i) {
    ASSERT_EQ(call("PUT", "c/docs/" + std::to_string(i),
                   "{\"vector\":[" + std::to_string(i) + "]}")
                  .status,
              200);
  }
  EXPECT_TRUE(has(call("GET", "c"), R"("virtual_nodes":1,)"));
  EXPECT_FALSE(has(call("GET", "c"), "resizing_to"));
  EXPECT_EQ(call("PATCH", "c", R"({"virtual_nodes":0})").status, 400);
  EXPECT_EQ(call("PATCH", "c", R"({"virtual_nodes":65})").status, 400);
  EXPECT_EQ(call("PATCH", "c", R"({"virtual_nodes":"x"})").status, 400);
  EXPECT_EQ(call("PATCH", "c", R"({})").status, 400);
  HttpResponse begun = call("PATCH", "c", R"({"virtual_nodes":4})");
  EXPECT_EQ(begun.status, 200) << begun.body;
  EXPECT_TRUE(has(begun, R"("virtual_nodes":1,"resizing_to":4,)"))
      << begun.body;
  EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
  EXPECT_TRUE(has(call("GET", "c"), R"("virtual_nodes":1,"resizing_to":4,)"));
  EXPECT_TRUE(has(call("GET", ""), R"("virtual_nodes":1,"resizing_to":4,)"));
  const HttpResponse other = call("PATCH", "c", R"({"virtual_nodes":2})");
  EXPECT_EQ(other.status, 409) << other.body;
  EXPECT_TRUE(has(other, "changing to 4 already")) << other.body;
  EXPECT_EQ(call("PATCH", "c", R"({"virtual_nodes":4})").status, 200);
  stop = 5;
  EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
  // Reads use the new parts from here on.
  EXPECT_TRUE(has(call("GET", "c"), R"("virtual_nodes":4,"resizing_to":4,)"));
  const HttpResponse back = call("PATCH", "c", R"({"virtual_nodes":1})");
  EXPECT_EQ(back.status, 409) << back.body;
  EXPECT_TRUE(has(back, "cannot be stopped")) << back.body;
  stop = 8;
  EXPECT_EQ(store->Work().code(), StatusCode::kCancelled);
  EXPECT_TRUE(has(call("GET", "c"), R"("virtual_nodes":4,"max_vectors")"));
  const HttpResponse soon = call("PATCH", "c", R"({"virtual_nodes":2})");
  EXPECT_EQ(soon.status, 409) << soon.body;
  EXPECT_TRUE(has(soon, "try again")) << soon.body;
  stop = 0;
  ASSERT_TRUE(store->Work().ok());
  EXPECT_TRUE(has(call("GET", "c"), R"("virtual_nodes":4,"max_vectors")"));
  EXPECT_TRUE(has(call("POST", "c/search", R"({"vector":[7],"top_k":1})"),
                  R"("id":"7")"));
  // And back, with the worker that every server has.
  PartitionedStore::Options options;
  options.poll_ms = 5;
  PartitionedStore server(std::make_unique<Shared>(catalog_.get()), options);
  const ApiHandler served(&server);
  HttpRequest request;
  request.method = "PATCH";
  request.path = "/v1/collections/c";
  request.body = R"({"virtual_nodes":1})";
  EXPECT_EQ(served.Handle(request).status, 200);
  request.method = "GET";
  request.body.clear();
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (has(served.Handle(request), "resizing_to") &&
         std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_TRUE(
      has(served.Handle(request), R"("virtual_nodes":1,"max_vectors")"));
  EXPECT_TRUE(has(call("POST", "c/search", R"({"vector":[7],"top_k":1})"),
                  R"("id":"7")"));
}

TEST_F(ResizeTest, GivesUpAfterRepeatedAborts) {
  auto store = Store(false, [](const std::string& op, const std::string&) {
    return op == "write" ? Status::Aborted("busy") : Status::Ok();
  });
  ASSERT_TRUE(catalog_->CreateCollection(Info("c", 1)).ok());
  Row row = MakeRow("r1");
  EXPECT_EQ(store->Write("c", {row}, {}).code(), StatusCode::kUnavailable);

  int updates = 0;
  auto changing = Store(false, [&](const std::string& op, const std::string&) {
    if (op != "update") return Status::Ok();
    return ++updates == 1 ? Status::Ok() : Status::Aborted("busy");
  });
  CollectionChanges both;
  both.ttl_seconds = 30;
  both.virtual_nodes = 2;
  EXPECT_EQ(changing->UpdateCollection("c", both).status().code(),
            StatusCode::kAborted);

  auto blocked = Store(false, [](const std::string& op, const std::string&) {
    return op == "update" ? Status::Aborted("busy") : Status::Ok();
  });
  EXPECT_EQ(Resize(*blocked, 2).code(), StatusCode::kAborted);
}

}  // namespace
}  // namespace aster
