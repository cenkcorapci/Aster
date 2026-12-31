#pragma once

// The catalog of a server that belongs to a cluster. `aster serve` uses it in
// place of the Catalog of a single node; both are a CollectionStore. The files
// that implement it are listed at the class. docs/cluster.md describes the
// cluster to its users, and docs/consistency.md why it works.

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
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

#include "aster/cluster/identity.h"
#include "aster/cluster/membership.h"
#include "aster/cluster/record.h"
#include "aster/cluster/transport.h"
#include "aster/core/status.h"
#include "aster/distributed/gossip.h"
#include "aster/server/catalog.h"

namespace aster::cluster {

// A ballot round of 0 or the largest value is not used. A round more than
// this far past the round already seen is refused.
inline constexpr uint64_t kMaxBallotJump = 1 << 20;

inline bool BallotRoundUnusable(uint64_t round) {
  return round == 0 || round == UINT64_MAX;
}

// True if `round` is unusable, or farther ahead of `seen` than an honest
// ballot moves.
inline bool BallotRoundTooFar(uint64_t round, uint64_t seen) {
  if (BallotRoundUnusable(round)) return true;
  return round > seen && round - seen > kMaxBallotJump;
}

// A voter reply may name a round ahead of this node. A round far ahead is
// ignored, so the reply cannot freeze later ballots.
inline bool BallotReplyAdoptable(uint64_t round, uint64_t seen) {
  if (round == 0 || round == UINT64_MAX) return false;
  return round <= seen || round - seen <= kMaxBallotJump;
}

// Highest promised round that is not farther ahead of the other reports
// than an honest ballot moves. A round that cannot be followed by another
// ballot is dropped: the next proposal would be the largest round, or past it.
inline uint64_t RecoveredPromise(const std::vector<uint64_t>& rounds,
                                 uint64_t seen = 0) {
  uint64_t best = 0;
  for (size_t i = 0; i < rounds.size(); ++i) {
    const uint64_t round = rounds[i];
    if (round == 0 || round >= std::numeric_limits<uint64_t>::max() - 2) {
      continue;
    }
    uint64_t others = 0;
    bool any_other = false;
    for (size_t j = 0; j < rounds.size(); ++j) {
      if (j == i || rounds[j] == 0 ||
          rounds[j] >= std::numeric_limits<uint64_t>::max() - 2) {
        continue;
      }
      others = std::max(others, rounds[j]);
      any_other = true;
    }
    if (any_other && round > others && round - others > kMaxBallotJump) {
      continue;
    }
    // One report far ahead of what this node already promised is not taken.
    // A wiped node has no promise yet; a lone voter answer is then the
    // remaining copy, and two answers still have to agree.
    if (seen > 0 && BallotRoundTooFar(round, seen) && round > seen) continue;
    best = std::max(best, round);
  }
  return best;
}

struct ClusterOptions {
  std::string node_id;
  // host:port at which the other nodes reach this one. It listens on that
  // port, at `host`.
  std::string address;
  // Addresses of some nodes, to find the cluster by. A node without seeds, or
  // whose own address is the first of them, begins a cluster if it finds none.
  std::vector<std::string> seeds;
  std::string datacenter = "dc1";
  std::string rack = "rack1";
  // How many nodes take part in agreement on records, if there are as many.
  uint32_t voters = 5;
  std::string host = "0.0.0.0";  // to listen on
  std::string key;               // cluster key, the same on all nodes; required
  // For collections that do not say.
  uint32_t replication_factor = 3;  // or the number of nodes, while fewer
  Consistency write_consistency = Consistency::kQuorum;
  Consistency read_consistency = Consistency::kQuorum;
  uint64_t request_timeout_ms = 10'000;
  // How often replicas are compared when nothing looks wrong.
  uint64_t repair_interval_ms = 3'600'000;
  // A delete is remembered for at least this long.
  uint64_t tombstone_margin_ms = 600'000;
  // How long a node that starts waits to gossip with a majority of the voters
  // before it is ready without them.
  uint64_t introduction_ms = 10'000;
  // How often a node gossips, and after how much silence another one counts
  // as down (see DetectorFor). Tests make both short.
  uint64_t gossip_interval_ms = 1000;
  uint64_t failure_timeout_ms = 5000;
  // How long a node that starts with a known id waits for proposals from its
  // previous process. It must cover request_timeout_ms. Tests shorten both.
  uint64_t recovery_wait_ms = 60'000;
};

// The collections of a cluster, seen from one of its nodes. Each collection is
// on `replication.factor` nodes in full; any node answers any request, by
// asking those. See docs/cluster.md for what it guarantees and
// tla/AsterCluster.tla for why.
//
//   schema.cc       records, agreed on by a majority of the voters
//   topology.cc     gossip, joining, and the maintenance of the topology
//   coordinator.cc  requests of clients
//   replica.cc      requests of other nodes to the copies here
//   repair.cc       moving and comparing copies
//   membership.h    the rules of all this, without network
class ClusterCatalog : public CollectionStore {
 public:
  // Checks the options, opens the collections in `local.data_dir` and starts to
  // listen. Joining the cluster goes on in the background: see Ready().
  static Result<std::unique_ptr<ClusterCatalog>> Open(ClusterOptions options,
                                                      Catalog::Options local);
  // Ends requests to other nodes and waits for those in progress here.
  ~ClusterCatalog() override;

  // Changes of collections need a majority of the voters, and fail with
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
  Result<std::optional<Row>> Read(const std::string& collection,
                                  const RowId& id,
                                  std::optional<Consistency> consistency,
                                  uint32_t layout = 0) const override;
  Result<std::vector<SearchHit>> Find(
      const std::string& collection, const SearchRequest& request,
      std::optional<Consistency> consistency) const override;

  Status ConfirmLayout(const std::string& collection,
                       uint32_t layout) const override;

  // From all copies that are up, of which enough must be complete to have
  // every acknowledged write. They learn of the generation before they answer.
  Status Export(const std::string& collection, uint32_t piece, uint32_t pieces,
                uint32_t layout, const RowSink& sink) const override;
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
  // Whether this node has joined, has met a majority of the voters or waited
  // long enough for them, and has complete copies of what it should have.
  bool Ready() const override;
  std::optional<ClusterState> Cluster() const override;
  Status RemoveNode(const std::string& id, bool force) override;
  QueryRegistry& queries() const override { return queries_; }
  std::vector<QueryInfo> Queries(const std::string& client) const override;
  size_t StopQueries(const std::string& id,
                     const std::string& client) const override;

  uint16_t port() const { return server_->port(); }
  // The copies here, for tests.
  Catalog& local() { return *local_; }
  // A request to `node`, sent as this node. Tests use it where a raw Peer
  // cannot greet as a member.
  Reply AskForTest(std::string_view node, uint8_t op,
                   std::string_view payload) const;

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
    kGossip = 1,
    kRecords,
    kPrepare,
    kAccept,
    kLearn,
    // A node that is not a member asks a member to add it. The member
    // proposes that change; the joining node does not vote.
    kAdmit = 22,
    kQueries = 100,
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
    kCopy,         // kMerge of a coordinator, with the generation it knows
    kExport,       // generation-checked list with copy completeness
    kExportFetch,  // generation-checked fetch
  };

  struct Answer {
    std::string node;
    Reply reply;
  };
  // Which answers a request at some level needs.
  class Need {
   public:
    Need(const Record& record, Consistency level, std::string_view local = {});
    // `whole`: nodes with a complete copy, `any`: all that answered.
    bool Met(const std::vector<std::string>& whole,
             const std::vector<std::string>& any) const;
    bool Uses(const std::string& node) const;
    bool One() const;
    bool TakesOneFrom(const std::string& node) const;
    // A copy must see a source that overlaps any global or local quorum.
    bool Intersects(const std::vector<std::string>& sources,
                    bool include_target = false) const;

   private:
    using Groups = std::vector<std::vector<std::string>>;
    std::vector<std::string> old_, next_;
    Groups old_datacenters_, next_datacenters_;
    Consistency level_;
  };
  // Whether these answers are enough. Called with a lock held: must be quick.
  using Judge = std::function<bool(const std::vector<Answer>&)>;
  Need Required(const Record& record, Consistency level) const;

  ClusterCatalog(ClusterOptions options);
  Status Start(Catalog::Options local);

  // --- schema.cc ---
  EntryPtr GetEntry(const std::string& name) const;
  std::vector<EntryPtr> Entries() const;
  RecordPtr Known(const std::string& name) const;
  // The record of a collection that exists, asking the others if need be.
  Result<RecordPtr> Lookup(const std::string& name) const;
  // Learns what a majority of the voters knows.
  Status Refresh() const;
  // The same for a node that has not joined yet.
  Status RefreshFromVoters() const;
  // A member that was asked for a record it has not learned asks the voters
  // on the maintenance thread. The handler itself must not wait.
  void NeedRecords() const;
  // Calls `each` for the records in an answer to kRecords, with the votes of
  // the node for them. False if the answer is malformed.
  struct Votes {
    Ballot promised, accepted;
    RecordPtr value;  // null = none
  };
  static bool ForEachRecord(
      std::string_view records,
      const std::function<void(Record known, Votes votes)>& each);
  // kUnavailable while this node cannot answer for the cluster.
  Status Usable() const;
  void LearnAll(std::string_view records, const std::string& from) const;
  // Learns a record only when a quorum of the voters reported that record.
  // True if the topology those voters agreed on is the one this node knows.
  bool LearnAgreed(const std::vector<Answer>& answers) const;
  // Takes note of a chosen record and makes the copy here follow it.
  Status Learn(const Record& record, bool sync_topology = false) const;
  // Whether `from` may push `record` with kLearn.
  Status AllowPushedLearn(const Record& record, const std::string& from) const;
  Status Apply(Entry& entry) const;  // needs the gate closed
  // Compare-and-set. `change` gets the current record, and gives the next one
  // or an error.
  using Change = std::function<Result<Record>(const Record& current)>;
  Result<RecordPtr> Propose(const std::string& name, const Change& change);
  // R3: null if this node may vote in `epoch`, else its refusal. Needs mu_.
  std::optional<Reply> RefuseVoteLocked(uint64_t epoch,
                                        uint64_t topology_seq) const;
  // The two votes of a round of agreement, and what this node knows. The
  // formats are at the definitions.
  Reply Prepare(std::string_view payload, const std::string& from) const;
  Reply Accept(std::string_view payload, const std::string& from) const;
  // Votes are for members, including votes on the topology. The ballot must
  // name the sender.
  Status AllowVote(const std::string& name, const std::string& ballot_node,
                   const std::string& from) const;
  Reply Records(std::string_view payload) const;
  // The same on two nodes that know the same records. Needs mu_.
  uint64_t RecordsDigestLocked() const;
  // The nodes that a collection should be on. With `keep`, those come first and
  // then what is up; without, it depends on the topology only.
  Result<std::vector<std::string>> Place(
      const Record& topology, const std::string& name, uint32_t factor,
      const std::vector<std::string>* keep,
      const DatacenterCopies& requested) const;
  // How many members may have copies: those that are not leaving.
  uint32_t Places() const;
  // Starts a move if the collection should be elsewhere.
  Status Rearrange(Record* record) const;
  // `placeholder`: only takes the name; ConfigureCollection says the rest.
  Status Create(const CollectionInfo& info, bool placeholder);
  // The CLUSTER file in the data directory: records, votes, state of copies.
  // Save takes save_mu_ and mu_.
  Status Load();
  Status Save(const RecordPtr& joining_topology = nullptr) const;

  // --- topology.cc ---
  // What this node knows of the topology; seq 0 if nothing yet. Never null.
  RecordPtr Topology() const;
  // Whether a node counts as up; this one always does.
  bool Up(const std::string& node) const;
  // Null if the node has not told its address yet.
  std::shared_ptr<Peer> FindPeer(const std::string& id) const;
  std::vector<std::shared_ptr<Peer>> Peers() const;
  void GossipLoop();
  // Tells the others of this node, makes peers_ and their liveness follow
  // what is known, and exchanges state with some nodes.
  void GossipRound();
  // Empty if this greeting may be accepted. `confirm` is set when the sender
  // must confirm the nonce. Called on a connection thread.
  std::string AdmitGreeting(const Greeting& greeting,
                            std::string* confirm) const;
  // Stores the public key of a member whose greeting was accepted, and the
  // address that greeting named.
  void RememberGreeting(const Greeting& greeting, bool confirmed);
  // Address a changed member key must confirm at. Empty if none is bound.
  std::string BoundAddress(const std::string& id) const;
  // Bound address, or the address the topology recorded when the node joined.
  // Empty if neither is known. Gossip is not used: another caller can speak
  // that id.
  std::string DialAddress(const std::string& id) const;
  // Records that address unless another one is already bound. False if a
  // different address is bound.
  bool BindAddress(const std::string& id, const std::string& address) const;
  // Binds each member address the topology recorded, when none is bound yet.
  void BindMemberAddresses(const Record& topology) const;
  // True while a connection that greeted as `from` may still speak. A member
  // may do so only with the key stored for that member.
  bool GreetingStillBound(const std::string& from,
                          std::string_view public_key) const;
  // Drops addresses heard before this node knew the cluster. Those greetings
  // were not bound to a member key.
  void ForgetHeardAddresses() const;
  // A node that left the topology must not keep its key, its bound address,
  // or a join that was queued before it left. The id can join again.
  void ForgetDepartedMembers(const Record& before, const Record& after) const;
  // Drops keys and addresses saved for ids that the loaded topology no longer
  // lists.
  void ForgetAbsentMembers(const Record& topology) const;
  // Drops a peer whose address is gone or has changed. Holds peers_mu_.
  void RetirePeer(
      std::map<std::string, std::shared_ptr<Peer>>::iterator* it) const;
  // All that this node knows, as a GossipWire.
  std::string GossipState() const;
  // Takes in what another node knows. `from_seed`: the answer came from a
  // seed that this node dialled, which may introduce members before the
  // topology is known.
  void MergeGossip(const GossipWire& message, bool from_seed = false) const;
  // The request of another node: both tell all.
  Reply Gossip(std::string_view payload, const std::string& from) const;
  // The answer to a request of this node. Gets the records of the other one if
  // they differ. `seed`: the peer that was asked, if by its address only.
  bool GossipAnswered(const Reply& reply, Peer* seed,
                      const std::string& asked) const;
  // Until this returns true, the node knows less than it should: section 6 of
  // the design. Sets join_error_ otherwise.
  bool TryJoin();
  // Asks a member to add this node. The member proposes the change later.
  Status AskAdmit();
  // Queues that request. Called on a connection thread, so it does not
  // propose.
  Reply QueueJoin(std::string_view payload, const std::string& from) const;
  // Proposes the queued additions. True if one was added.
  bool AdmitPending();
  // Begins a cluster with this node alone.
  bool Bootstrap();
  // R5: takes over the votes of enough other voters.
  RecordPtr TakeOver();
  bool FinishJoin(const RecordPtr& topology);
  // What every node, and what the leader, does for the topology. True if there
  // is more to do now.
  bool MaintainTopology();
  bool Retire(const RecordPtr& topology, const std::string& id);
  std::set<std::string> StoreTopologyOnVoters(
      const RecordPtr& topology, const std::vector<std::string>& voters) const;

  // R4, the settle pass.
  Status Settle(const RecordPtr& topology);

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
                      std::optional<Consistency> consistency,
                      uint32_t layout) const;
  // Flush and Compact, on every copy.
  Status AskMembers(const std::string& name, Op op,
                    const std::function<void(Reader&)>& each) const;
  // The newest versions that `node` has of some rows.
  Result<std::vector<Row>> FetchRows(const KnownRecord& record,
                                     const std::string& node,
                                     const std::vector<RowId>& ids,
                                     Clock::time_point deadline,
                                     std::optional<uint32_t> layout = {}) const;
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
  // Marks nodes that were asked and have not answered.
  void MarkSilentSlow(const std::vector<std::string>& nodes, size_t sent,
                      const std::vector<Answer>& answers) const;
  void MarkMissingStatesSlow(const std::vector<std::string>& nodes,
                             const std::vector<Answer>& states) const;
  Status RepairFailed(const std::string& node, const Status& status) const;

  // --- replica.cc ---
  Reply Handle(uint8_t op, std::string_view payload,
               const std::string& from) const;
  // A request of this node to itself.
  Reply Here(uint8_t op, std::string_view payload) const {
    return Handle(op, payload, self_);
  }
  Reply HandleCopy(uint8_t op, Reader in, const std::string& from) const;
  // Lets a request with this record use the copy here. False: `reply` says
  // why not. `from` is the node that sent the record.
  bool Admit(const KnownRecord& record, const std::string& from, Hold* hold,
             Reply* reply) const;
  // The record that a request begins with; null if it is malformed.
  RecordPtr TakeRecord(Reader* in) const;
  // `limited`: the limits of the collection hold, as for writes of clients.
  Reply ApplyRows(Hold& hold, Db& db, Reader& in, bool limited) const;

  // --- repair.cc ---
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
  std::string state_path_;

  // Shared with callbacks of `local_`. Defined in purge_bounds.h.
  struct PurgeBounds;
  std::shared_ptr<PurgeBounds> bounds_;
  std::unique_ptr<Catalog> local_;

  // Locks are taken in this order: a gate, apply_mu_, save_mu_, mu_. mu_ is
  // never held while waiting for the disk or another node, and never together
  // with gossip_mu_. peers_mu_ is taken last.
  mutable std::mutex mu_;
  mutable std::unordered_map<std::string, EntryPtr> entries_;
  EntryPtr topology_;  // that of kTopologyName; set once, by Start()
  bool joined_ = false;
  // Whom this node has exchanged gossip with since it started.
  mutable std::set<std::string> met_;
  std::string join_error_;
  mutable std::mutex save_mu_;   // before mu_
  mutable std::mutex apply_mu_;  // one collection at a time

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
  mutable std::atomic<bool> records_due_{false};

  // --- Gossip. The rest of this needs gossip_mu_ unless it says otherwise. ---
  mutable std::mutex gossip_mu_;
  SteadyGossipClock gossip_clock_;
  mutable Gossiper gossiper_;
  // Another node that gossips under the id of this one, at another address.
  struct Twin {
    HeartbeatState heartbeat;
    std::string address;
    Clock::time_point advanced;  // when its heartbeat last did
  };
  mutable std::optional<Twin> twin_;
  // False while this node only listens: before it knows that its id is its
  // own (TryJoin).
  std::atomic<bool> announce_{false};
  // A seed knows records, so there is a cluster to join.
  mutable std::atomic<bool> cluster_exists_{false};
  // At least one round in which all configured peers reported no topology.
  std::atomic<bool> seeds_clear_{false};
  // Of the gossip thread alone: who was up in the last round.
  std::set<std::string> was_up_;
  // Of the maintenance thread alone: since when TryJoin has listened for
  // another node with this id.
  std::optional<Clock::time_point> listening_since_;
  // The maintenance thread has successfully added this process to the
  // topology, but may still be fetching records or persisting that it joined.
  bool freshly_added_ = false;
  // This process asked a member to add it. Seeing the id later is that join.
  bool asked_join_ = false;
  // Nodes that asked to join, by id. The maintenance thread proposes them.
  struct Admission {
    std::string address;
    std::string datacenter;
    std::string rack;
  };
  mutable std::mutex admit_mu_;
  mutable std::map<std::string, Admission> admissions_;
  // Bumped when a removal drops joins that were queued before it.
  mutable uint64_t admit_generation_ = 0;
  // Address a member greeting must confirm at when the key changed. Gossip
  // does not choose it: a caller that is not that member can gossip.
  mutable std::mutex bound_mu_;
  mutable std::map<std::string, std::string> bound_addresses_;

  std::unique_ptr<NodeIdentity> identity_;
  std::unique_ptr<InternodeServer> server_;
  std::thread gossip_thread_, maintenance_thread_;
  // The other nodes that have told their address, by id. They change while the
  // server runs; a Peer that is replaced waits in retired_ until nobody uses it
  // and is destroyed by the gossip thread, never by one of its own callbacks.
  mutable std::mutex peers_mu_;
  mutable std::map<std::string, std::shared_ptr<Peer>> peers_;
  mutable std::vector<std::shared_ptr<Peer>> retired_;  // under peers_mu_
  // The seeds other than this node, greeted without an id. Set by Start().
  std::vector<std::unique_ptr<Peer>> seed_peers_;
};

// What this release can do, for others to know by gossip: 1 = columns and
// expiry.
inline constexpr uint32_t kLevel = 1;

// The longest a proposal can use promises from other nodes.
inline constexpr uint64_t kMaxTimeoutMs = 60'000;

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
