#pragma once

// The catalog of a server that belongs to a cluster. `aster serve` uses it in
// place of the Catalog of a single node; both are a CollectionStore. The files
// that implement it are listed at the class. docs/cluster.md describes the
// cluster to its users, and docs/consistency.md why it works.

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "aster/cluster/record.h"
#include "aster/cluster/transport.h"
#include "aster/core/status.h"
#include "aster/server/catalog.h"

namespace aster::cluster {

struct NodeAddress {
  std::string id;
  std::string host;
  uint16_t port = 0;
};

// Parses "id=host:port". An IPv6 address may be in brackets.
Result<NodeAddress> ParseNode(const std::string& text);

struct ClusterOptions {
  std::string node_id;
  // Every node, this one included. The same on all nodes.
  std::vector<NodeAddress> nodes;
  // Nodes to move collections away from, before they are taken off the list.
  std::vector<std::string> leaving;
  std::string host = "0.0.0.0";  // to listen on, at this node's port
  std::string key;               // the same on all nodes; required
  // For collections that do not say.
  uint32_t replication_factor = 3;  // or the number of nodes, if fewer
  Consistency write_consistency = Consistency::kQuorum;
  Consistency read_consistency = Consistency::kQuorum;
  uint64_t request_timeout_ms = 10'000;
  // How often replicas are compared when nothing looks wrong.
  uint64_t repair_interval_ms = 3'600'000;
  // A delete is remembered for at least this long.
  uint64_t tombstone_margin_ms = 600'000;
  // How long a node that starts waits to hear from every other one before it is
  // ready without them.
  uint64_t introduction_ms = 10'000;
};

// The collections of a cluster, seen from one of its nodes. Each collection is
// on `replication.factor` nodes in full; any node answers any request, by
// asking those. See docs/cluster.md for what it guarantees and
// tla/AsterCluster.tla for why.
//
//   schema.cc       records of collections, agreed on by a majority; joining
//   coordinator.cc  requests of clients
//   replica.cc      requests of other nodes to the copies here
//   repair.cc       heartbeats, moving and comparing copies
class ClusterCatalog : public CollectionStore {
 public:
  // Checks the options, opens the collections in `local.data_dir` and starts to
  // listen. Joining the cluster goes on in the background: see Ready().
  static Result<std::unique_ptr<ClusterCatalog>> Open(ClusterOptions options,
                                                      Catalog::Options local);
  // Ends requests to other nodes and waits for those in progress here.
  ~ClusterCatalog() override;

  // Changes of collections need a majority of all nodes, and fail with
  // kUnavailable without one. They may take effect later nevertheless.
  Status CreateCollectionCreated(const std::string& name) override;
  Status ConfigureCollection(const CollectionInfo& info) override;
  Status CreateCollection(const CollectionInfo& info) override;
  Result<CollectionInfo> UpdateCollection(
      const std::string& name, const CollectionChanges& changes) override;
  Status DropCollection(const std::string& name) override;
  std::vector<CollectionInfo> ListCollections() const override;
  Result<CollectionInfo> Describe(const std::string& name) const override;

  // kUnavailable: too few copies answered in time. A write may be on some of
  // them then, and spread to the others later.
  Status Write(const std::string& collection, std::vector<Row> rows,
               const WriteOptions& options) override;
  Status Remove(const std::string& collection, const RowId& id,
                Timestamp timestamp, const WriteOptions& options) override;
  Result<std::optional<Row>> Read(
      const std::string& collection, const RowId& id,
      std::optional<Consistency> consistency) const override;
  Result<std::vector<SearchHit>> Find(
      const std::string& collection, const SearchRequest& request,
      std::optional<Consistency> consistency) const override;

  Status Flush(const std::string& collection,
               CatalogFlushStats* stats = nullptr) override;
  Status Compact(const std::string& collection) override;
  // Only the copies on this node, unlike Flush.
  Status FlushAll(size_t* flushed) override;
  Status CatchUp() const override { return Refresh(); }
  Result<std::shared_ptr<const CollectionShape>> Shape(
      const std::string& collection) const override;
  UsageStats Usage() const override;
  Result<CollectionStats> Statistics(
      const std::string& collection) const override;
  // Whether this node has joined, has met the others or waited long enough for
  // them, and has complete copies of what it should have.
  bool Ready() const override;
  std::optional<ClusterState> Cluster() const override;
  QueryRegistry& queries() const override { return queries_; }
  std::vector<QueryInfo> Queries(const std::string& client) const override;
  size_t StopQueries(const std::string& id,
                     const std::string& client) const override;

  uint16_t port() const { return server_->port(); }
  // The copies here, for tests.
  Catalog& local() { return *local_; }

 private:
  // How far this node's copy of a collection is.
  struct Copy {
    bool complete = false;  // may answer quorum reads
    bool ready = false;     // has what it needs for the move under way
    bool wipe = false;      // what is there must go first
    bool applied = false;   // the files are what the record says
  };
  // The number of a round of agreement. Ordered; the id of the proposer keeps
  // those of two nodes apart.
  struct Ballot {
    uint64_t round = 0;
    std::string node;
    auto operator<=>(const Ballot&) const = default;
  };
  // Lets requests use a copy side by side, but not while it is being changed.
  class Gate {
   public:
    // Waits while the gate is closed.
    void Enter();
    void Leave();
    // Returns once nobody is inside. Never call it between Enter and Leave of
    // the same thread.
    void Close();
    void Open();
    // Keeps requests out as long as it lives.
    class Closed {
     public:
      explicit Closed(Gate& gate) : gate_(gate) { gate_.Close(); }
      ~Closed() { gate_.Open(); }
      Closed(const Closed&) = delete;
      Closed& operator=(const Closed&) = delete;

     private:
      Gate& gate_;
    };

   private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool closed_ = false;
    size_t inside_ = 0;
  };
  // What this node knows of one collection. Never removed, also when the
  // collection is dropped.
  struct Entry {
    Gate gate;
    // The rest needs mu_. What `known` and `copy` say about files changes only
    // with the gate closed.
    RecordPtr known;  // chosen by a majority; never null
    Copy copy;
    Ballot promised;
    Ballot accepted;
    RecordPtr value;  // with `accepted`; null = none

    // Not stored.
    std::set<std::string> pulled;            // copied from at this stage
    std::set<std::string> dirty;             // may lack writes
    std::map<std::string, uint64_t> synced;  // when the last sync began, ms
    uint64_t late_tombstone = 0;             // when a delete last came late, ms
  };
  using EntryPtr = std::shared_ptr<Entry>;

  // Reading `known` and `copy` for one request on the copy here, and keeping
  // them as they are.
  class Hold {
   public:
    Hold() = default;
    ~Hold() { Leave(); }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
    void Enter(EntryPtr entry) {
      entry->gate.Enter();
      entry_ = std::move(entry);
    }
    void Leave() {
      if (entry_ != nullptr) entry_->gate.Leave();
      entry_ = nullptr;
    }
    Entry& entry() { return *entry_; }

    RecordPtr record;
    Copy copy;

   private:
    EntryPtr entry_;
  };

  // Requests between nodes. The numbers are part of the protocol.
  enum Op : uint8_t {
    kPing = 1,
    kRecords,
    kPrepare,
    kAccept,
    kLearn,
    kQueries = 100,  // since 1.9
    kStop,
    // From here on: about the copy of one collection. They begin with its
    // record.
    kState = 6,
    kWrite,
    kMerge,
    kGet,
    kSearch,
    kStates,
    kFlush,
    kCompact,
    kStats,
    kDigest,
    kList,
    kFetch,
    kDirty,
  };

  struct Answer {
    std::string node;
    Reply reply;
  };
  // Which answers a request at some level needs.
  class Need {
   public:
    Need(const Record& record, Consistency level)
        : old_(record.replicas), next_(record.next()), level_(level) {}
    // `whole`: nodes with a complete copy, `any`: all that answered.
    bool Met(const std::vector<std::string>& whole,
             const std::vector<std::string>& any) const;

   private:
    std::vector<std::string> old_, next_;
    Consistency level_;
  };
  // Whether these answers are enough. Called with a lock held: must be quick.
  using Judge = std::function<bool(const std::vector<Answer>&)>;

  ClusterCatalog(ClusterOptions options);
  Status Start(Catalog::Options local);

  // --- schema.cc ---
  EntryPtr GetEntry(const std::string& name) const;
  std::vector<EntryPtr> Entries() const;
  RecordPtr Known(const std::string& name) const;
  // The record of a collection that exists, asking the others if need be.
  Result<RecordPtr> Lookup(const std::string& name) const;
  // Learns what a majority knows.
  Status Refresh() const;
  void LearnAll(std::string_view records) const;
  // Takes note of a chosen record and makes the copy here follow it.
  Status Learn(const Record& record) const;
  Status Apply(Entry& entry) const;  // needs the gate closed
  // Compare-and-set. `change` gets the current record, and gives the next one
  // or an error.
  using Change = std::function<Result<Record>(const Record& current)>;
  Result<RecordPtr> Propose(const std::string& name, const Change& change);
  // The two votes of a round of agreement, and what this node knows. The
  // formats are at the definitions.
  Reply Prepare(std::string_view payload) const;
  Reply Accept(std::string_view payload) const;
  Reply Records(std::string_view payload) const;
  // The same on two nodes that know the same records. Needs mu_.
  uint64_t RecordsDigestLocked() const;
  // The nodes that a collection should be on. With `keep`, those come first and
  // then what is up; without, it depends on the configuration only.
  Result<std::vector<std::string>> Place(
      const std::string& name, uint32_t factor,
      const std::vector<std::string>* keep) const;
  // Starts a move if the collection should be elsewhere.
  Status Rearrange(Record* record) const;
  // `placeholder`: only takes the name; ConfigureCollection says the rest.
  Status Create(const CollectionInfo& info, bool placeholder);
  // The CLUSTER file in the data directory: records, votes, state of copies.
  // Save takes save_mu_ and mu_.
  Status Load();
  Status Save() const;
  // Until this returns true, the node knows less than it should.
  bool TryJoin();

  // --- coordinator.cc ---
  // One request to one node, which may be this one.
  Reply Ask(const std::string& node, uint8_t op, std::string_view payload,
            Clock::time_point deadline) const;
  // Sends a request to the first `initial` nodes, and to one more whenever one
  // fails or takes long, until `judge` is content. `each` gets every answer,
  // late ones too.
  std::vector<Answer> AskAll(uint8_t op, std::string payload,
                             const std::vector<std::string>& nodes,
                             size_t initial, Clock::time_point deadline,
                             const Judge& judge,
                             std::function<void(const Answer&)> each = {},
                             const std::atomic<bool>* cancel = nullptr) const;
  // Members in the order to ask them for a read, and how many are enough.
  std::pair<std::vector<std::string>, size_t> ReadOrder(const Record& record,
                                                        const Need& need) const;
  // True if an answer showed that `record` is out of date.
  bool LearnFrom(const std::vector<Answer>& answers) const;
  // The error for the client when `answers` were not enough.
  static Status Failure(const std::vector<Answer>& answers);
  Clock::time_point Deadline() const;
  // In microseconds. Later than `after` and all that this node gave before.
  Timestamp NextTimestamp(Timestamp after) const;
  Status WriteRows(const std::string& name, std::vector<Row> rows,
                   const WriteOptions& options);
  // The newest version, tombstones too, after nodes that lacked it got it.
  Result<Row> ReadRow(const std::string& name, const RowId& id,
                      std::optional<Consistency> consistency) const;
  // Flush and Compact, on every copy.
  Status AskMembers(const std::string& name, Op op,
                    const std::function<void(Reader&)>& each) const;
  // The newest versions that `node` has of some rows.
  Result<std::vector<Row>> FetchRows(const KnownRecord& record,
                                     const std::string& node,
                                     const std::vector<RowId>& ids,
                                     Clock::time_point deadline) const;
  // Rows that lack in copies.
  using Behind = std::map<std::string, std::vector<RowId>>;  // node -> ids
  // `holders`: which node to get a row from.
  Status Repair(const KnownRecord& record, const Behind& behind,
                const std::unordered_map<RowId, std::string>& holders,
                Clock::time_point deadline) const;
  // Looks at one set of answers to a search. True: `out` is the result; false:
  // ask again.
  Result<bool> MergeHits(const KnownRecord& record,
                         const std::vector<Answer>& answers, bool last_try,
                         Clock::time_point deadline,
                         std::vector<SearchHit>* out) const;
  // Whether all nodes that are up know columns, expiry and virtual nodes, as
  // far as the collection has them.
  Status CheckLevel(const CollectionInfo& info) const;
  // Has `node` compared soon, because it may lack a write.
  void MarkDirty(const std::string& name, const std::string& node) const;
  Peer* FindPeer(const std::string& id) const;

  // --- replica.cc ---
  Reply Handle(uint8_t op, std::string_view payload) const;
  Reply HandleCopy(uint8_t op, Reader in) const;
  // Lets a request with this record use the copy here. False: `reply` says
  // why not.
  bool Admit(const KnownRecord& record, Hold* hold, Reply* reply) const;
  // The record that a request begins with; null if it is malformed.
  RecordPtr TakeRecord(Reader* in) const;
  // `limited`: the limits of the collection hold, as for writes of clients.
  Reply ApplyRows(Hold& hold, Db& db, Reader& in, bool limited) const;

  // --- repair.cc ---
  // Asks how the node is, and for its records if they differ.
  void Heartbeat(Peer& peer);
  void MaintenanceLoop();
  // One pass over the collections. True if there is more to do now.
  bool Maintain();
  bool MaintainCollection(const EntryPtr& entry);
  // Brings the copy here up to that of `node`, and with `both` the other way
  // round too. NotFound if that one is not complete.
  Status Sync(const EntryPtr& entry, const RecordPtr& record,
              const std::string& node, bool both);
  // Sets up to when merges here may forget deletes.
  void UpdatePurgeBound(const std::string& name, Entry& entry);
  bool Stopping() const { return stop_.load(); }

  const ClusterOptions options_;
  const std::string& self_;  // options_.node_id
  std::vector<std::string> node_ids_;
  std::string state_path_;

  // Shared with callbacks of `local_`. Defined in purge_bounds.h.
  struct PurgeBounds;
  std::shared_ptr<PurgeBounds> bounds_;
  std::unique_ptr<Catalog> local_;

  // Locks are taken in this order: a gate, apply_mu_, save_mu_, mu_. mu_ is
  // never held while waiting for the disk or another node.
  mutable std::mutex mu_;
  mutable std::unordered_map<std::string, EntryPtr> entries_;
  bool joined_ = false;
  std::set<std::string> met_;  // who answered since this node started
  std::string join_error_;
  std::map<std::string, NodeState> states_;  // of the other nodes
  mutable std::mutex save_mu_;               // before mu_
  mutable std::mutex apply_mu_;              // one collection at a time

  const Clock::time_point started_ = Clock::now();
  // Highest timestamp given, and highest round of agreement seen.
  mutable std::atomic<Timestamp> last_timestamp_{0};
  mutable std::atomic<uint64_t> max_round_{0};
  mutable QueryRegistry queries_;
  mutable std::atomic<uint64_t> upserts_{0}, deletes_{0}, searches_{0},
      gets_{0};

  std::atomic<bool> stop_{false};
  mutable std::mutex wake_mu_;
  mutable std::condition_variable wake_;
  mutable bool work_waiting_ = false;
  // Makes the maintenance thread look for work at once.
  void Wake() const;

  std::unique_ptr<InternodeServer> server_;
  std::vector<std::thread> threads_;
  // Last, so that it goes first: its callbacks use the rest.
  std::vector<std::unique_ptr<Peer>> peers_;
};

// What this release can do, for others to know: 1 = columns and expiry.
inline constexpr uint32_t kLevel = 1;

// Milliseconds since the epoch.
uint64_t WallMs();
// Of a generator per thread, seeded by the system. Not for secrets.
uint64_t RandomBits();

// Rows between nodes: a count, then each as in aster/db/row_codec.h.
void EncodeRows(const std::vector<Row>& rows, Writer* out);
Result<std::vector<Row>> DecodeRows(Reader* in);

// Digests of the rows whose hash is in the same of these buckets are combined.
inline constexpr size_t kBuckets = 4096;
struct Bucket {
  uint64_t digest = 0;
  uint32_t rows = 0;
  bool operator==(const Bucket&) const = default;
};
// A version of a row, for comparing copies.
struct RowVersion {
  RowStamp stamp;
  bool tombstone = false;
  bool forgettable = false;  // a delete that all replicas know of
};
// The digests of all buckets, without deletes from before `purge_before`
// (microseconds).
std::vector<Bucket> DigestOf(const Db& db, Timestamp purge_before);
// The versions of rows in the given buckets.
std::unordered_map<RowId, RowVersion> VersionsOf(
    const Db& db, const std::vector<bool>& buckets, Timestamp purge_before);

}  // namespace aster::cluster
