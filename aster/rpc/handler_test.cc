#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <memory>
#include <set>
#include <string>

#include "Aster.h"
#include "aster/rpc/handler.h"
#include "aster/server/catalog.h"
#include "aster/server/partitioned_store.h"

namespace aster {
namespace rpc {
namespace {

std::string TempDir(const char* name) {
  return std::string(::testing::TempDir()) + "/" + name;
}

class HandlerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    Catalog::Options opt;
    opt.data_dir = TempDir("handler_fixture");
    std::filesystem::remove_all(opt.data_dir);
    opt.wal_sync = SyncPolicy::kNever;
    auto opened = Catalog::Open(opt);
    ASSERT_TRUE(opened.ok());
    catalog_ = std::move(opened.value());
    handler_ = std::make_unique<AsterHandler>(catalog_.get());
  }

  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<AsterHandler> handler_;
};

TEST_F(HandlerTest, ConfigureRejectsInvalidFields) {
  CollectionConfig cfg;
  cfg.__set_name("bad");
  VectorConfig vc;
  vc.__set_dimension(0);
  vc.__set_metric(DistanceMetric::COSINE);
  cfg.__set_vector(vc);
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected dimension error";
  } catch (const AsterError& e) {
    EXPECT_EQ(e.code, static_cast<int32_t>(StatusCode::kInvalidArgument));
  }

  vc.__set_dimension(4);
  vc.__set_metric(static_cast<DistanceMetric::type>(99));
  cfg.__set_vector(vc);
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected metric error";
  } catch (const AsterError&) {
  }

  handler_->createCollection("bad");
  vc.__set_metric(DistanceMetric::L2);
  cfg.__set_vector(vc);
  cfg.__set_storageMode(static_cast<StorageMode::type>(99));
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected storage mode error";
  } catch (const AsterError&) {
  }

  cfg.__set_storageMode(StorageMode::WARM);
  ResourceLimits lim;
  lim.__set_maxVectors(-1);
  cfg.__set_resourceLimits(lim);
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected maxVectors error";
  } catch (const AsterError&) {
  }

  lim.__set_maxVectors(0);
  lim.__set_memoryBudgetBytes(-1);
  cfg.__set_resourceLimits(lim);
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected memoryBudgetBytes error";
  } catch (const AsterError&) {
  }

  lim.__set_memoryBudgetBytes(0);
  lim.__set_maxQps(-1);
  cfg.__set_resourceLimits(lim);
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected maxQps error";
  } catch (const AsterError&) {
  }

  lim.__set_maxQps(0);
  lim.__set_storageQuotaBytes(-1);
  cfg.__set_resourceLimits(lim);
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected storageQuotaBytes error";
  } catch (const AsterError&) {
  }

  lim.__set_storageQuotaBytes(0);
  lim.__set_isolation(static_cast<IsolationLevel::type>(99));
  cfg.__set_resourceLimits(lim);
  try {
    handler_->configureCollection(cfg);
    FAIL() << "expected isolation error";
  } catch (const AsterError&) {
  }
}

TEST_F(HandlerTest, UpsertGetSearchRoundTrip) {
  CollectionConfig cfg;
  cfg.__set_name("demo");
  VectorConfig vc;
  vc.__set_dimension(3);
  vc.__set_metric(DistanceMetric::DOT);
  cfg.__set_vector(vc);
  handler_->createCollection(cfg.name);
  handler_->configureCollection(cfg);

  Document doc;
  doc.__set_id("x");
  std::string bytes(3 * sizeof(float), '\0');
  float vec[3] = {1.0f, 2.0f, 3.0f};
  std::memcpy(bytes.data(), vec, bytes.size());
  doc.__set_vector(bytes);
  doc.__set_metadata("meta");
  std::set<std::string> doc_tags;
  doc_tags.insert("t1");
  doc.__set_tags(doc_tags);
  handler_->upsert("demo", doc, ConsistencyLevel::ONE);

  Document got;
  handler_->get(got, "demo", "x", ConsistencyLevel::ONE);
  EXPECT_EQ(got.id, "x");
  EXPECT_TRUE(got.__isset.metadata);
  EXPECT_TRUE(got.__isset.tags);

  std::set<std::string> tags;
  tags.insert("t1");
  SearchRequest req;
  req.__set_collection("demo");
  req.__set_vector(bytes);
  req.__set_topK(2);
  req.__set_efSearch(32);
  req.__set_tags(tags);
  SearchResponse resp;
  handler_->search(resp, req);
  ASSERT_FALSE(resp.hits.empty());
  EXPECT_EQ(resp.hits[0].id, "x");

  Document bad;
  bad.__set_id("y");
  bad.__set_vector("abc");
  try {
    handler_->upsert("demo", bad, ConsistencyLevel::ONE);
    FAIL() << "expected bad vector length";
  } catch (const AsterError&) {
  }
}

TEST_F(HandlerTest, DropMissingCollectionFails) {
  try {
    handler_->dropCollection("missing");
    FAIL() << "expected drop error";
  } catch (const AsterError& e) {
    EXPECT_EQ(e.code, static_cast<int32_t>(StatusCode::kNotFound));
  }
}

TEST_F(HandlerTest, ReplicationNeedsACluster) {
  CollectionConfig config;
  config.__set_name("many");
  config.vector.__set_dimension(2);
  handler_->createCollection("many");
  config.__set_replicationFactor(3);
  EXPECT_THROW(handler_->configureCollection(config), AsterError);
  config.__set_replicationFactor(1);
  EXPECT_NO_THROW(handler_->configureCollection(config));
}

class Overlay : public CollectionStore {
 public:
  explicit Overlay(Catalog* inner) : inner_(inner) {}
  Status CreateCollectionCreated(const std::string& name) override {
    return inner_->CreateCollectionCreated(name);
  }
  Status ConfigureCollection(const CollectionInfo& info) override {
    return inner_->ConfigureCollection(info);
  }
  Status CreateCollection(const CollectionInfo& info) override {
    return inner_->CreateCollection(info);
  }
  Result<CollectionInfo> UpdateCollection(
      const std::string& name, const CollectionChanges& changes) override {
    return inner_->UpdateCollection(name, changes);
  }
  Status CreatePart(const std::string& head,
                    const CollectionInfo& part) override {
    return inner_->CreatePart(head, part);
  }
  Status DropCollection(const std::string& name) override {
    return inner_->DropCollection(name);
  }
  std::vector<CollectionInfo> ListCollections() const override {
    return inner_->ListCollections();
  }
  Result<CollectionInfo> Describe(const std::string& name) const override {
    auto info = inner_->Describe(name);
    if (!info.ok() || !inject_) return info;
    CollectionInfo described = std::move(info).value();
    described.replication.factor = 3;
    described.replication.datacenters = {{"east", 1}, {"west", 2}};
    described.replication.write = write_;
    described.replication.read = read_;
    described.resize_phase = phase_;
    described.next_nodes = next_nodes_;
    described.virtual_nodes = virtual_nodes_;
    return described;
  }
  Status Write(const std::string& collection, std::vector<Row> rows,
               const WriteOptions& options) override {
    return inner_->Write(collection, std::move(rows), options);
  }
  Status Remove(const std::string& collection, const RowId& id,
                Timestamp timestamp, const WriteOptions& options) override {
    return inner_->Remove(collection, id, timestamp, options);
  }
  Result<std::optional<Row>> Read(const std::string& collection,
                                  const RowId& id,
                                  std::optional<Consistency> consistency,
                                  uint32_t layout) const override {
    return inner_->Read(collection, id, consistency, layout);
  }
  Result<std::vector<aster::SearchHit>> Find(
      const std::string& collection, const aster::SearchRequest& request,
      std::optional<Consistency> consistency) const override {
    return inner_->Find(collection, request, consistency);
  }
  Status Export(const std::string& collection, uint32_t piece, uint32_t pieces,
                uint32_t layout, const RowSink& sink) const override {
    return inner_->Export(collection, piece, pieces, layout, sink);
  }
  Status Flush(const std::string& collection,
               CatalogFlushStats* stats) override {
    return inner_->Flush(collection, stats);
  }
  Status Compact(const std::string& collection) override {
    return inner_->Compact(collection);
  }
  Status FlushAll(size_t* flushed) override {
    return inner_->FlushAll(flushed);
  }
  Result<std::shared_ptr<const CollectionShape>> Shape(
      const std::string& collection) const override {
    return inner_->Shape(collection);
  }
  UsageStats Usage() const override { return inner_->Usage(); }
  Result<CollectionStats> Statistics(
      const std::string& collection) const override {
    return inner_->Statistics(collection);
  }
  QueryRegistry& queries() const override { return inner_->queries(); }

  Consistency write_ = Consistency::kLocalOne;
  Consistency read_ = Consistency::kEachQuorum;
  ResizePhase phase_ = ResizePhase::kCopying;
  uint32_t next_nodes_ = 4;
  uint32_t virtual_nodes_ = 2;
  bool inject_ = true;

 private:
  Catalog* inner_;
};

TEST_F(HandlerTest, DescribesAndUpdatesCollections) {
  CollectionConfig cfg;
  cfg.__set_name("demo");
  cfg.vector.__set_dimension(2);
  cfg.vector.__set_metric(DistanceMetric::L2);
  handler_->createCollection("demo");
  cfg.__set_datacenters({{"east", 0}});
  EXPECT_THROW(handler_->configureCollection(cfg), AsterError);
  cfg.__set_datacenters({{"east", 1}});
  EXPECT_THROW(handler_->configureCollection(cfg), AsterError);
  cfg.__isset.datacenters = false;
  cfg.__set_writeConsistency(ConsistencyLevel::LOCAL_ONE);
  cfg.__set_readConsistency(ConsistencyLevel::LOCAL_QUORUM);
  handler_->configureCollection(cfg);

  CollectionDescription described;
  handler_->describeCollection(described, "demo");
  EXPECT_EQ(described.name, "demo");
  EXPECT_EQ(described.writeConsistency, ConsistencyLevel::LOCAL_ONE);
  EXPECT_EQ(described.readConsistency, ConsistencyLevel::LOCAL_QUORUM);

  CollectionUpdate empty;
  CollectionDescription ignored;
  EXPECT_THROW(handler_->updateCollection(ignored, "demo", empty), AsterError);

  CollectionUpdate bad_nodes;
  bad_nodes.__set_virtualNodes(0);
  EXPECT_THROW(handler_->updateCollection(ignored, "demo", bad_nodes),
               AsterError);

  CollectionUpdate bad_dc;
  bad_dc.__set_datacenters({{"east", 65}});
  EXPECT_THROW(handler_->updateCollection(ignored, "demo", bad_dc), AsterError);

  CollectionUpdate bad_factor;
  bad_factor.__set_replicationFactor(0);
  EXPECT_THROW(handler_->updateCollection(ignored, "demo", bad_factor),
               AsterError);

  CollectionUpdate consistency;
  consistency.__set_writeConsistency(ConsistencyLevel::ALL);
  consistency.__set_readConsistency(ConsistencyLevel::QUORUM);
  EXPECT_THROW(handler_->updateCollection(ignored, "demo", consistency),
               AsterError);
  EXPECT_THROW(handler_->describeCollection(ignored, "missing"), AsterError);

  Overlay overlay(catalog_.get());
  AsterHandler described_handler(&overlay);
  for (const auto& [level, expected] :
       {std::pair{Consistency::kOne, ConsistencyLevel::ONE},
        std::pair{Consistency::kQuorum, ConsistencyLevel::QUORUM},
        std::pair{Consistency::kAll, ConsistencyLevel::ALL},
        std::pair{Consistency::kLocalQuorum, ConsistencyLevel::LOCAL_QUORUM}}) {
    overlay.write_ = level;
    overlay.read_ = level;
    CollectionDescription got;
    described_handler.describeCollection(got, "demo");
    EXPECT_EQ(got.writeConsistency, expected);
    EXPECT_EQ(got.readConsistency, expected);
    EXPECT_EQ(got.replicationFactor, 3);
    EXPECT_EQ(got.datacenters.at("west"), 2);
    EXPECT_EQ(got.resizingTo, 4);
    EXPECT_EQ(got.virtualNodes, 2);
  }
  overlay.phase_ = ResizePhase::kSwitched;
  overlay.write_ = static_cast<Consistency>(99);
  overlay.read_ = Consistency::kEachQuorum;
  CollectionDescription switched;
  described_handler.describeCollection(switched, "demo");
  EXPECT_EQ(switched.virtualNodes, 4);
  EXPECT_EQ(switched.writeConsistency, ConsistencyLevel::QUORUM);
  EXPECT_EQ(switched.readConsistency, ConsistencyLevel::EACH_QUORUM);

  auto* forwarded = new Overlay(catalog_.get());
  forwarded->inject_ = false;
  PartitionedStore store(std::unique_ptr<CollectionStore>(forwarded),
                         PartitionedStore::Options{.background = false});
  AsterHandler resizing(&store);
  CollectionUpdate nodes;
  nodes.__set_virtualNodes(2);
  CollectionDescription begun;
  resizing.updateCollection(begun, "demo", nodes);
  EXPECT_EQ(begun.resizingTo, 2);

  std::string bytes(2 * sizeof(float), '\0');
  float vec[2] = {1.0f, 0.0f};
  std::memcpy(bytes.data(), vec, bytes.size());
  Document doc;
  doc.__set_id("x");
  doc.__set_vector(bytes);
  handler_->upsert("demo", doc, ConsistencyLevel::LOCAL_ONE);
  handler_->upsert("demo", doc, ConsistencyLevel::LOCAL_QUORUM);
  handler_->upsert("demo", doc, ConsistencyLevel::EACH_QUORUM);
  Document got;
  handler_->get(got, "demo", "x", ConsistencyLevel::EACH_QUORUM);
  EXPECT_EQ(got.id, "x");
  try {
    handler_->upsert("demo", doc, static_cast<ConsistencyLevel::type>(99));
    FAIL() << "expected unknown consistency";
  } catch (const AsterError&) {
  }
}

}  // namespace
}  // namespace rpc
}  // namespace aster
