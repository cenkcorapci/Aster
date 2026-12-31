// Requests of clients: which copies to ask, and what to make of the answers.
// Any node can do this for any collection, with or without a copy of its own.
//
// Every request to a copy carries the record it was made for. If an answer has
// a later one (LearnFrom), the request starts over with that, so that answers
// of two different sets of nodes are never added up. The reasons are in
// docs/consistency.md, "How it works: a cluster".

#include <algorithm>
#include <bit>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "aster/cluster/cluster_catalog.h"
#include "aster/core/hash.h"
#include "aster/db/row_codec.h"
#include "aster/metrics/metrics.h"

namespace aster::cluster {
namespace {

// A read asks another node when one has not answered for this long.
constexpr auto kPatience = std::chrono::seconds(1);
// Merges and index builds of large collections take a while.
constexpr auto kMaintenanceTime = std::chrono::hours(1);
// A stored timestamp this far ahead was sent by a client, and is left alone.
constexpr Timestamp kMaxClockSkew = 3'600'000'000;
// How soon a stopped query stops waiting for other nodes.
constexpr auto kCancelCheck = std::chrono::milliseconds(50);
// Attempts that changes by others may spoil before a request gives up.
constexpr int kMaxTries = 8;
// Rounds of a search that finds outdated hits. The last one returns what is
// current among them.
constexpr int kMaxSearchRounds = 4;
// For listing a piece of an export, and for each of its batches of rows.
constexpr auto kExportTime = std::chrono::minutes(1);
constexpr size_t kExportRows = 500;

// Decides between writes with the same timestamp, the same way everywhere.
Version ContentVersion(const Row& row) {
  // The highest there is: a delete wins over a write of the same time.
  constexpr Version kDelete = ~Version{0};
  if (row.tombstone) return kDelete;
  uint64_t hash = Hash64(row.metadata, row.vector.size());
  hash = Hash64({reinterpret_cast<const char*>(row.vector.data()),
                 row.vector.size() * sizeof(float)},
                hash);
  for (const std::string& tag : row.tags) hash = Hash64(tag, hash + 1);
  if (!row.fields.empty()) hash = Hash64(row.fields, hash + 2);
  if (row.expires_at != 0) {
    const uint64_t at = row.expires_at;
    hash = Hash64({reinterpret_cast<const char*>(&at), sizeof(at)}, hash + 3);
  }
  return hash == kDelete ? 1 : hash;
}

size_t CountOf(const std::vector<std::string>& set,
               const std::vector<std::string>& in) {
  return static_cast<size_t>(std::count_if(
      set.begin(), set.end(),
      [&](const std::string& node) { return Contains(in, node); }));
}

// Answers about a copy begin with whether it is complete.
bool Whole(const Reply& reply) {
  return reply.ok() && Reader(reply.body).Bool();
}

}  // namespace

ClusterCatalog::Need::Need(const Record& record, Consistency level,
                           std::string_view local)
    : old_(record.replicas), next_(record.next()), level_(level) {
  if (level != Consistency::kLocalOne && level != Consistency::kLocalQuorum &&
      level != Consistency::kEachQuorum)
    return;
  const auto group = [&](const std::vector<std::string>& nodes) {
    std::map<std::string_view, std::vector<std::string>> by_dc;
    for (const std::string& node : nodes) {
      by_dc[record.replica_datacenters.at(node)].push_back(node);
    }
    return by_dc;
  };
  if (level_ == Consistency::kEachQuorum) {
    for (auto& [_, nodes] : group(old_))
      old_datacenters_.push_back(std::move(nodes));
    for (auto& [_, nodes] : group(next_))
      next_datacenters_.push_back(std::move(nodes));
  } else {
    const auto select = [&](std::vector<std::string>* nodes) {
      auto by_dc = group(*nodes);
      const auto it = by_dc.find(local);
      if (it != by_dc.end()) *nodes = std::move(it->second);
    };
    select(&old_);
    select(&next_);
  }
}

ClusterCatalog::Need ClusterCatalog::Required(const Record& record,
                                              Consistency level) const {
  return Need(record, level, options_.datacenter);
}

bool ClusterCatalog::Need::Uses(const std::string& node) const {
  return Contains(old_, node) || Contains(next_, node);
}

bool ClusterCatalog::Need::One() const {
  return level_ == Consistency::kOne || level_ == Consistency::kLocalOne;
}

bool ClusterCatalog::Need::TakesOneFrom(const std::string& node) const {
  return Contains(old_, node);
}

bool ClusterCatalog::Need::Intersects(const std::vector<std::string>& sources,
                                      bool include_target) const {
  const auto covers = [&](const auto& nodes, const Groups& datacenters) {
    return CountOf(nodes, sources) >= Quota(nodes.size()) &&
           std::ranges::all_of(datacenters, [&](const auto& dc) {
             return CountOf(dc, sources) >= Quota(dc.size());
           });
  };
  return covers(old_, old_datacenters_) &&
         (!include_target || covers(next_, next_datacenters_));
}

bool ClusterCatalog::Need::Met(const std::vector<std::string>& whole,
                               const std::vector<std::string>& any) const {
  // During a move, a majority of the old copies and of the new ones must take
  // part, so that requests overlap with those before and after it. New copies
  // need not be complete: they are still being made.
  const size_t old_whole = CountOf(old_, whole);
  switch (level_) {
    case Consistency::kOne:
      return old_whole >= 1;
    case Consistency::kLocalOne:
      return old_whole >= 1 && CountOf(next_, any) >= 1;
    case Consistency::kQuorum:
    case Consistency::kLocalQuorum:
      return old_whole >= Quorum(old_.size()) &&
             CountOf(next_, any) >= Quorum(next_.size());
    case Consistency::kEachQuorum: {
      const auto met = [](const Groups& groups, const auto& answers) {
        return std::ranges::all_of(groups, [&](const auto& dc) {
          return CountOf(dc, answers) >= Quorum(dc.size());
        });
      };
      return !old_datacenters_.empty() && met(old_datacenters_, whole) &&
             met(next_datacenters_, any);
    }
    case Consistency::kAll:
      return old_whole == old_.size() && CountOf(next_, any) == next_.size();
  }
  return false;
}

Clock::time_point ClusterCatalog::Deadline() const {
  return Clock::now() + std::chrono::milliseconds(options_.request_timeout_ms);
}

void ClusterCatalog::MarkSilentSlow(const std::vector<std::string>& nodes,
                                    size_t sent,
                                    const std::vector<Answer>& answers) const {
  for (size_t i = 0; i < sent; ++i) {
    if (std::none_of(answers.begin(), answers.end(),
                     [&](const Answer& a) { return a.node == nodes[i]; })) {
      if (const auto peer = FindPeer(nodes[i])) peer->set_slow();
    }
  }
}

void ClusterCatalog::MarkMissingStatesSlow(
    const std::vector<std::string>& nodes,
    const std::vector<Answer>& states) const {
  for (const std::string& node : nodes) {
    const auto peer = FindPeer(node);
    if (peer != nullptr &&
        std::none_of(states.begin(), states.end(),
                     [&](const Answer& a) { return a.node == node; })) {
      peer->set_slow();
    }
  }
}

Status ClusterCatalog::RepairFailed(const std::string& node,
                                    const Status& status) const {
  if (const auto peer = FindPeer(node);
      peer != nullptr && status.code() == StatusCode::kUnavailable) {
    peer->set_slow();
  }
  return status;
}

Reply ClusterCatalog::Ask(const std::string& node, uint8_t op,
                          std::string_view payload,
                          Clock::time_point deadline) const {
  if (node == self_) return Here(op, payload);
  const auto peer = FindPeer(node);
  if (peer == nullptr) {
    return {Status::Unavailable("node " + node + " is not known here yet"),
            false,
            {}};
  }
  return peer->Call(op, payload, deadline);
}

Reply ClusterCatalog::AskForTest(std::string_view node, uint8_t op,
                                 std::string_view payload) const {
  if (node == self_) return Here(op, payload);
  const auto peer = FindPeer(std::string(node));
  if (peer == nullptr) {
    return {Status::Unavailable("node " + std::string(node) +
                                " is not known here yet"),
            false,
            {}};
  }
  return peer->Call(op, payload, Clock::now() + std::chrono::seconds(5),
                    /*even_if_down=*/true);
}

std::vector<ClusterCatalog::Answer> ClusterCatalog::AskAll(
    uint8_t op, std::string payload, const std::vector<std::string>& nodes,
    size_t initial, Clock::time_point deadline, const Judge& judge,
    std::function<void(const Answer&)> each,
    const std::atomic<bool>* cancel) const {
  // Outlives this call, for the answers that come late.
  struct Gathered {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<Answer> answers;
    size_t failures = 0;
  };
  const auto gathered = std::make_shared<Gathered>();
  const auto text = std::make_shared<const std::string>(std::move(payload));
  const auto add = [gathered, each = std::move(each)](Answer answer) {
    if (each) each(answer);
    {
      std::lock_guard lock(gathered->mu);
      if (!answer.reply.ok()) ++gathered->failures;
      gathered->answers.push_back(std::move(answer));
    }
    gathered->cv.notify_all();
  };
  // Sends to the nodes up to `end`. This node does its part on this thread.
  size_t sent = 0;
  const auto send_until = [&](size_t end) {
    bool here = false;
    for (; sent < std::min(end, nodes.size()); ++sent) {
      const std::string& node = nodes[sent];
      if (node == self_) {
        here = true;
      } else if (const auto peer = FindPeer(node); peer != nullptr) {
        peer->Send(op, text, deadline,
                   [add, node](Reply reply) { add({node, std::move(reply)}); });
      } else {
        add({node, Ask(node, op, *text, deadline)});
      }
    }
    // Last, so that the others work meanwhile.
    if (here) add({self_, Here(op, *text)});
  };
  send_until(initial);

  std::unique_lock lock(gathered->mu);
  size_t failures = 0;
  for (auto patience = Clock::now() + kPatience;;) {
    if (judge(gathered->answers)) return gathered->answers;
    if (cancel != nullptr && *cancel) return gathered->answers;
    const bool all_sent = sent == nodes.size();
    const bool all_answered = gathered->answers.size() == sent;
    if ((all_sent && all_answered) || Clock::now() >= deadline) {
      return gathered->answers;
    }
    // One more node if one failed, or nothing has come for a while. Those that
    // did not answer are asked last by later requests.
    if (!all_sent && (all_answered || gathered->failures > failures ||
                      Clock::now() >= patience)) {
      failures = gathered->failures;
      if (Clock::now() >= patience) {
        MarkSilentSlow(nodes, sent, gathered->answers);
      }
      lock.unlock();
      send_until(sent + 1);
      lock.lock();
      patience = Clock::now() + kPatience;
      continue;
    }
    const size_t seen = gathered->answers.size();
    Clock::time_point until =
        all_sent ? deadline : std::min(deadline, patience);
    if (cancel != nullptr) until = std::min(until, Clock::now() + kCancelCheck);
    gathered->cv.wait_until(lock, until,
                            [&] { return gathered->answers.size() > seen; });
  }
}

std::pair<std::vector<std::string>, size_t> ClusterCatalog::ReadOrder(
    const Record& record, const Need& need) const {
  // Ranks: 0 this node, if its copy is complete; 1 other old copies; 2 nodes
  // that only the move adds; 3 this node with an incomplete copy; 4 slow; 5
  // down.
  struct Candidate {
    int rank;
    int distance;
    uint64_t order;
    std::string node;
  };
  bool complete = false;
  {
    std::lock_guard lock(mu_);
    if (const auto it = entries_.find(record.name); it != entries_.end()) {
      complete = it->second->copy.complete && it->second->copy.applied;
    }
  }
  std::vector<Candidate> candidates;
  const RecordPtr topology = Topology();
  for (const std::string& node : record.Members()) {
    if (!need.Uses(node)) continue;
    int rank = 1;
    if (node == self_) {
      rank = complete ? 0 : 3;
    } else if (const auto peer = FindPeer(node);
               peer == nullptr || !peer->up()) {
      rank = 5;
    } else if (peer->slow()) {
      rank = 4;
    } else if (!Contains(record.replicas, node)) {
      rank = 2;
    }
    const Member* member = FindMember(*topology, node);
    const int distance =
        member == nullptr || member->datacenter != options_.datacenter ? 2
        : member->rack == options_.rack                                ? 0
                                                                       : 1;
    // Spreads the load over replicas at the same distance.
    candidates.push_back({rank, distance, RandomBits(), node});
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) {
              return std::tie(a.rank, a.distance, a.order) <
                     std::tie(b.rank, b.distance, b.order);
            });
  std::vector<std::string> nodes;
  size_t initial = 0;
  for (const Candidate& candidate : candidates) {
    nodes.push_back(candidate.node);
    // As many as are enough if all of them have what they should.
    if (initial == 0 && need.Met(nodes, nodes)) initial = nodes.size();
  }
  return {nodes, initial == 0 ? nodes.size() : initial};
}

bool ClusterCatalog::LearnFrom(const std::vector<Answer>& answers) const {
  bool stale = false;
  for (const Answer& answer : answers) {
    if (!answer.reply.status.ok() || !answer.reply.stale) continue;
    // The body is whatever that node sent back. The chosen record is the one
    // the voters stored, so a stale answer only starts that refresh.
    stale = true;
  }
  if (stale) (void)RefreshFromVoters();
  return stale;
}

Status ClusterCatalog::Failure(const std::vector<Answer>& answers) {
  size_t ok = 0;
  std::string why;
  for (const Answer& answer : answers) {
    const Status& st = answer.reply.status;
    if (answer.reply.ok()) {
      ++ok;
    } else if (!st.ok() && st.code() != StatusCode::kUnavailable) {
      return st;  // says more than that too few did it
    } else if (why.empty()) {
      why = st.message();
    }
  }
  return Status::Unavailable("not enough replicas answered (" +
                             std::to_string(ok) + " did" +
                             (why.empty() ? "" : "; " + why) + ")");
}

void ClusterCatalog::MarkDirty(const std::string& name,
                               const std::string& node) const {
  if (stop_.load()) return;
  RecordPtr record;
  {
    std::lock_guard lock(mu_);
    const auto it = entries_.find(name);
    if (it == entries_.end()) return;
    record = it->second->known;
    if (record->Has(self_)) {
      it->second->dirty.insert(node);
      return;
    }
  }
  // Only those with a copy can repair another one.
  for (const std::string& member : record->Members()) {
    const auto peer = FindPeer(member);
    if (member == node || peer == nullptr || !peer->up()) continue;
    Writer out;
    Encode(*record, &out);
    out.Bytes(node);
    peer->Send(kDirty, std::make_shared<const std::string>(out.Take()),
               Deadline(), [](Reply) {});
    return;
  }
}

Timestamp ClusterCatalog::NextTimestamp(Timestamp after) const {
  // Never the same twice, also when the clock is set back.
  const Timestamp now = WallMs() * 1000;
  Timestamp last = last_timestamp_.load();
  for (;;) {
    const Timestamp next = std::max({now, last + 1, after + 1});
    if (last_timestamp_.compare_exchange_weak(last, next)) return next;
  }
}

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

Status ClusterCatalog::WriteRows(const std::string& name, std::vector<Row> rows,
                                 const WriteOptions& options) {
  // Rows that got their timestamp from this server. Those with one of the
  // client keep it, whatever is newer.
  std::vector<Row*> timed;
  for (Row& row : rows) {
    if (options.raw) break;  // copies keep their stamps
    row.version = ContentVersion(row);
    if (options.now != 0 && row.timestamp == options.now) timed.push_back(&row);
  }
  const Clock::time_point deadline = Deadline();
  Timestamp newer = 0;
  for (int attempt = 0; attempt < kMaxTries && Clock::now() < deadline;) {
    const auto found = Lookup(name);
    if (!found.ok()) return found.status();
    const RecordPtr record = found.value();
    if (!record->info.configured()) {
      return Status::Unavailable("collection not configured");
    }
    const Need need = Required(
        *record,
        options.consistency.value_or(
            record->info.replication.write.value_or(Consistency::kQuorum)));
    const Timestamp now = timed.empty() ? 0 : NextTimestamp(newer);
    for (Row* row : timed) row->timestamp = now;
    Writer payload;
    Encode(*record, &payload);
    payload.U32(options.layout);
    payload.U64(now);
    EncodeRows(rows, &payload);

    // A copy that knows a later generation of the layout refuses, also every
    // reader that knows as little as this write, for good. So such a copy
    // counts like one that has the write: with enough of both, no reader of
    // that kind can miss it. The write itself is refused then.
    const auto fenced = [](const Answer& answer) {
      return answer.reply.status.code() == StatusCode::kAborted;
    };
    const auto met = [&](const std::vector<Answer>& answers) {
      std::vector<std::string> acks;
      for (const Answer& answer : answers) {
        if (answer.reply.ok() || fenced(answer)) acks.push_back(answer.node);
      }
      return need.Met(acks, acks);
    };
    const std::vector<std::string> members = record->Members();
    const std::vector<Answer> answers = AskAll(
        options.raw ? kCopy : kWrite, payload.Take(), members, members.size(),
        deadline, met, [this, name, fenced](const Answer& answer) {
          if (!answer.reply.ok() && !fenced(answer)) {
            MarkDirty(name, answer.node);
          }
        });
    // Acknowledgements from before and after a move do not add up.
    if (LearnFrom(answers)) continue;
    if (!met(answers)) {
      // Too few refused for that to be final. A replica that has not learned
      // the collection yet asks a voter, and this write can wait for that.
      const Status why = Failure(answers);
      if (why.code() == StatusCode::kUnavailable && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      return why.code() == StatusCode::kAborted
                 ? Status::Unavailable(why.message())
                 : why;
    }
    if (const auto it = std::find_if(answers.begin(), answers.end(), fenced);
        it != answers.end()) {
      return it->reply.status;
    }
    // Copies may have been lost and made anew meanwhile, see
    // MaintainCollection.
    if (Clock::now() >= deadline) return Status::Unavailable("timed out");

    // A node whose clock is ahead may have written the same document. This
    // write came later, so it has to win: every write that was acknowledged by
    // a quorum shows in the answers of another.
    newer = 0;
    for (const Answer& answer : answers) {
      if (answer.reply.ok()) {
        newer = std::max(newer, Reader(answer.reply.body).U64());
      }
    }
    // Otherwise again, with a timestamp after `newer`.
    if (newer == 0 || newer > WallMs() * 1000 + kMaxClockSkew) {
      if (options.timed != nullptr && !timed.empty()) *options.timed = now;
      return Status::Ok();
    }
    ++attempt;
  }
  return Status::Unavailable("too many changes at the same time; try again");
}

Status ClusterCatalog::Write(const std::string& collection,
                             std::vector<Row> rows,
                             const WriteOptions& options) {
  const size_t n = rows.size();
  if (n == 0) {
    const auto found = Lookup(collection);
    return found.ok() ? Status::Ok() : found.status();
  }
  const Status st = WriteRows(collection, std::move(rows), options);
  if (st.ok()) upserts_ += n;
  return st;
}

Status ClusterCatalog::Remove(const std::string& collection, const RowId& id,
                              Timestamp timestamp,
                              const WriteOptions& options) {
  std::vector<Row> rows(1);
  rows[0].id = id;
  rows[0].timestamp = timestamp;
  rows[0].tombstone = true;
  const Status st = WriteRows(collection, std::move(rows), options);
  if (st.ok()) ++deletes_;
  return st;
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

Result<std::vector<Row>> ClusterCatalog::FetchRows(
    const KnownRecord& record, const std::string& node,
    const std::vector<RowId>& ids, Clock::time_point deadline,
    std::optional<uint32_t> layout) const {
  std::vector<Row> rows;
  for (size_t begin = 0; begin < ids.size();) {
    Writer payload;
    Encode(record, &payload);
    if (layout) payload.U32(*layout);
    EncodeNames({ids.begin() + static_cast<std::ptrdiff_t>(begin), ids.end()},
                &payload);
    const Reply reply =
        Ask(node, layout ? kExportFetch : kFetch, payload.str(), deadline);
    if (!reply.ok()) {
      return reply.status.ok() ? Status::Unavailable("the collection moved")
                               : reply.status;
    }
    Reader in(reply.body);
    // An answer is limited in size, so it may cover only the first ids.
    const uint32_t looked_at = in.U32();
    auto some = DecodeRows(&in);
    if (!some.ok()) return some.status();
    if (looked_at == 0) return Status::Internal("malformed answer");
    begin += looked_at;
    for (Row& row : some.value()) rows.push_back(std::move(row));
  }
  return rows;
}

Status ClusterCatalog::Repair(
    const KnownRecord& record, const Behind& behind,
    const std::unordered_map<RowId, std::string>& holders,
    Clock::time_point deadline) const {
  // Reads go on with other nodes if one of these fails meanwhile.
  const auto limit = [&](const std::string& node, size_t rows) {
    const auto peer = FindPeer(node);
    return peer == nullptr
               ? deadline
               : std::min(deadline, Clock::now() + kPatience +
                                        std::chrono::milliseconds(rows));
  };
  const auto failed = [&](const std::string& node, const Status& status) {
    return RepairFailed(node, status);
  };
  // Gets every row once from a node that has it, then gives each node what it
  // lacks.
  std::map<std::string, std::set<RowId>> wanted;  // holder -> ids
  for (const auto& [_, ids] : behind) {
    for (const RowId& id : ids) wanted[holders.at(id)].insert(id);
  }
  std::unordered_map<RowId, Row> rows;
  for (const auto& [holder, ids] : wanted) {
    auto fetched = FetchRows(record, holder, {ids.begin(), ids.end()},
                             limit(holder, ids.size()));
    if (!fetched.ok()) return failed(holder, fetched.status());
    for (Row& row : fetched.value()) {
      RowId id = row.id;
      rows.emplace(std::move(id), std::move(row));
    }
  }
  for (const auto& [node, ids] : behind) {
    std::vector<Row> missing;
    for (const RowId& id : ids) {
      if (const auto it = rows.find(id); it != rows.end()) {
        missing.push_back(it->second);
      }
    }
    MetricsRegistry::Instance()
        .Counter("read_repairs_total")
        .Inc(missing.size());
    Writer payload;
    Encode(record, &payload);
    payload.U64(0);
    EncodeRows(missing, &payload);
    const Reply reply =
        Ask(node, kMerge, payload.str(), limit(node, missing.size()));
    if (!reply.ok()) {
      return reply.status.ok() ? Status::Unavailable("the collection moved")
                               : failed(node, reply.status);
    }
  }
  return Status::Ok();
}

Result<Row> ClusterCatalog::ReadRow(const std::string& name, const RowId& id,
                                    std::optional<Consistency> consistency,
                                    uint32_t layout) const {
  const Clock::time_point deadline = Deadline();
  Status why = Status::Unavailable("timed out");
  for (int attempt = 0; attempt == 0 || Clock::now() < deadline; ++attempt) {
    if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto found = Lookup(name);
    if (!found.ok()) return found.status();
    const RecordPtr record = found.value();
    if (!record->info.configured()) {
      return Status::Unavailable("collection not configured");
    }
    const Consistency level = consistency.value_or(
        record->info.replication.read.value_or(Consistency::kQuorum));
    const Need need = Required(*record, level);
    const auto met = [&](const std::vector<Answer>& answers) {
      std::vector<std::string> whole, any;
      for (const Answer& answer : answers) {
        if (answer.reply.ok()) any.push_back(answer.node);
        if (Whole(answer.reply)) whole.push_back(answer.node);
      }
      return need.Met(whole, any);
    };
    Writer payload;
    Encode(*record, &payload);
    payload.U32(layout);
    payload.Bytes(id);
    const auto [nodes, initial] = ReadOrder(*record, need);
    const std::vector<Answer> answers =
        AskAll(kGet, payload.Take(), nodes, initial, deadline, met);
    if (LearnFrom(answers)) continue;
    if (!met(answers)) {
      // A replica that has not learned the collection yet asks a voter.
      if (Clock::now() < deadline) continue;
      return Failure(answers);
    }

    // A tombstone with timestamp 0 stands for a document that nobody has.
    Row newest;
    newest.tombstone = true;
    std::string holder;
    std::vector<std::pair<std::string, RowStamp>> had;
    for (const Answer& answer : answers) {
      if (!answer.reply.ok() ||
          (need.One() &&
           (!Whole(answer.reply) || !need.TakesOneFrom(answer.node)))) {
        continue;
      }
      Reader in(answer.reply.body);
      (void)in.Bool();
      auto rows = DecodeRows(&in);
      if (!rows.ok()) return rows.status();
      if (rows.value().empty()) {
        had.push_back({answer.node, {}});
        continue;
      }
      Row& row = rows.value()[0];
      had.push_back({answer.node, StampOf(row)});
      if (holder.empty() || NewerThan(row, newest)) {
        newest = std::move(row);
        holder = answer.node;
      }
    }
    if (need.One() || holder.empty()) return newest;
    // Whoever reads after this must not get an older version, so a quorum has
    // to have this one before anybody hears of it.
    Behind behind;
    for (const auto& [node, stamp] : had) {
      if (NewerThan(StampOf(newest), stamp)) behind[node].push_back(id);
    }
    if (behind.empty()) return newest;
    why = Repair(*record, behind, {{id, holder}}, deadline);
    if (why.ok()) return newest;
  }
  return why;
}

Result<std::optional<Row>> ClusterCatalog::Read(
    const std::string& collection, const RowId& id,
    std::optional<Consistency> consistency, uint32_t layout) const {
  auto row = ReadRow(collection, id, consistency, layout);
  if (!row.ok()) return row.status();
  ++gets_;
  if (row.value().dead(WallMs() * 1000)) return std::optional<Row>();
  return std::optional<Row>(std::move(row).value());
}

Result<bool> ClusterCatalog::MergeHits(const KnownRecord& record,
                                       const std::vector<Answer>& answers,
                                       bool last_try,
                                       Clock::time_point deadline,
                                       std::vector<SearchHit>* out) const {
  struct List {
    std::string node;
    std::vector<SearchHit> hits;
  };
  // Step 1: if all copies found the same versions, that is the result.
  std::vector<List> lists;
  for (const Answer& answer : answers) {
    if (!answer.reply.ok()) continue;
    Reader in(answer.reply.body);
    (void)in.Bool();
    lists.push_back({answer.node, DecodeHits(&in)});
    if (!in.Done()) return Status::Internal("malformed answer");
  }
  const auto same = [](const List& a, const List& b) {
    return std::equal(a.hits.begin(), a.hits.end(), b.hits.begin(),
                      b.hits.end(), [](const SearchHit& x, const SearchHit& y) {
                        return x.id == y.id && !NewerThan(x.stamp, y.stamp) &&
                               !NewerThan(y.stamp, x.stamp);
                      });
  };
  if (std::all_of(lists.begin(), lists.end(),
                  [&](const List& list) { return same(list, lists[0]); })) {
    *out = std::move(lists[0].hits);
    return true;
  }

  // Step 2: ask the same copies which version they have of every hit. A hit may
  // have been replaced or deleted where it is missing.
  std::unordered_set<RowId> seen;
  std::vector<RowId> ids;
  for (const List& list : lists) {
    for (const SearchHit& hit : list.hits) {
      if (seen.insert(hit.id).second) ids.push_back(hit.id);
    }
  }
  Writer payload;
  Encode(record, &payload);
  EncodeNames(ids, &payload);
  std::vector<std::string> nodes;
  for (const List& list : lists) nodes.push_back(list.node);
  const std::vector<Answer> states =
      AskAll(kStates, payload.Take(), nodes, nodes.size(),
             std::min(deadline, Clock::now() + kPatience +
                                    std::chrono::milliseconds(ids.size())),
             [&](const std::vector<Answer>& got) {
               return got.size() == nodes.size();
             });
  if (LearnFrom(states)) return false;
  struct Newest {
    Db::RowState state;
    std::string holder;
  };
  std::unordered_map<RowId, Newest> newest;
  std::vector<std::vector<Db::RowState>> rows;
  for (const Answer& answer : states) {
    if (!answer.reply.ok()) return Failure(states);
    Reader in(answer.reply.body);
    std::vector<Db::RowState>& had = rows.emplace_back();
    for (const RowId& id : ids) {
      Db::RowState state;
      state.found = in.Bool();
      state.tombstone = in.Bool();
      state.stamp.timestamp = in.U64();
      state.stamp.version = in.U64();
      had.push_back(state);
      Newest& best = newest[id];
      if (state.found &&
          (!best.state.found || NewerThan(state.stamp, best.state.stamp))) {
        best = {state, answer.node};
      }
    }
    if (!in.Done()) return Status::Internal("malformed answer");
  }
  if (states.size() != nodes.size()) {
    MarkMissingStatesSlow(nodes, states);
    return Failure(states);
  }

  // Step 3: bring copies up to date before anybody hears of these versions, as
  // in ReadRow.
  Behind behind;
  std::unordered_map<RowId, std::string> holders;
  for (size_t node = 0; node < rows.size(); ++node) {
    for (size_t i = 0; i < ids.size(); ++i) {
      const Newest& best = newest[ids[i]];
      if (!best.state.found ||
          (rows[node][i].found &&
           !NewerThan(best.state.stamp, rows[node][i].stamp))) {
        continue;
      }
      behind[states[node].node].push_back(ids[i]);
      holders[ids[i]] = best.holder;
    }
  }
  if (!behind.empty()) {
    if (auto st = Repair(record, behind, holders, deadline); !st.ok()) {
      return st;
    }
  }

  // Step 4: join the lists without the hits that are outdated.
  bool outdated = false;
  std::unordered_map<RowId, SearchHit> best;
  for (List& list : lists) {
    for (SearchHit& hit : list.hits) {
      const Db::RowState& now = newest[hit.id].state;
      if (now.tombstone || NewerThan(now.stamp, hit.stamp)) {
        outdated = true;  // and in the way of others
        continue;
      }
      const auto [it, added] = best.try_emplace(hit.id, hit);
      if (!added && hit.score > it->second.score) it->second = std::move(hit);
    }
  }
  if (outdated && !last_try) return false;
  out->clear();
  for (auto& [_, hit] : best) out->push_back(std::move(hit));
  std::sort(out->begin(), out->end(),
            [](const SearchHit& a, const SearchHit& b) {
              return a.score != b.score ? a.score > b.score : a.id < b.id;
            });
  return true;
}

Result<std::vector<SearchHit>> ClusterCatalog::Find(
    const std::string& collection, const SearchRequest& requested,
    std::optional<Consistency> consistency) const {
  SearchRequest request = requested;
  if (!request.like.empty()) {
    auto row = ReadRow(collection, request.like, consistency, request.layout);
    if (!row.ok()) return row.status();
    if (row.value().dead(WallMs() * 1000))
      return Status::NotFound("document not found");
    const auto shape = Shape(collection);
    if (!shape.ok()) return shape.status();
    if (auto st = ResolveLike(*shape.value(), std::move(row.value().vector),
                              &request);
        !st.ok()) {
      return st;
    }
  }
  // Older nodes would not understand who asks. What else they do not know is
  // only in collections that they cannot have (CheckLevel).
  const auto peers = Peers();
  const RecordPtr topology = Topology();
  if (std::any_of(peers.begin(), peers.end(), [&](const auto& peer) {
        return peer->up() && peer->level() < 1 &&
               FindMember(*topology, peer->id()) != nullptr;
      })) {
    request.query_id.clear();
  }
  const uint32_t offset = request.offset;
  const uint32_t top_k = request.top_k;
  // Each copy returns the hits to skip too, as only the joined list shows which
  // ones they are.
  request.top_k += offset;
  request.offset = 0;

  const Clock::time_point deadline = Deadline();
  for (int round = 1; Clock::now() < deadline;) {
    const auto found = Lookup(collection);
    if (!found.ok()) return found.status();
    const RecordPtr record = found.value();
    if (!record->info.configured()) {
      return Status::Unavailable("collection not configured");
    }
    const Consistency level = consistency.value_or(
        record->info.replication.read.value_or(Consistency::kQuorum));
    const Need need = Required(*record, level);
    const auto met = [&](const std::vector<Answer>& answers) {
      std::vector<std::string> whole, any;
      for (const Answer& answer : answers) {
        if (answer.reply.ok()) any.push_back(answer.node);
        if (Whole(answer.reply)) whole.push_back(answer.node);
      }
      return need.Met(whole, any);
    };
    Writer payload;
    Encode(*record, &payload);
    payload.U32(request.layout);
    Encode(request, &payload);
    const auto [nodes, initial] = ReadOrder(*record, need);
    std::vector<Answer> answers =
        AskAll(kSearch, payload.Take(), nodes, initial, deadline, met, {},
               request.cancel);
    if (request.cancel != nullptr && *request.cancel) {
      return Status::Cancelled("query stopped");
    }
    if (LearnFrom(answers)) continue;
    if (!met(answers)) {
      // A replica that has not learned the collection yet asks a voter.
      if (Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      return Failure(answers);
    }
    // One complete copy decides alone; there is nothing to compare.
    if (need.One()) {
      std::erase_if(answers, [&](const Answer& a) {
        return !Whole(a.reply) || !need.TakesOneFrom(a.node);
      });
      answers.resize(1);
    }
    std::vector<SearchHit> hits;
    const auto merged =
        MergeHits(*record, answers, round >= kMaxSearchRounds, deadline, &hits);
    if (!merged.ok() && merged.status().code() == StatusCode::kUnavailable &&
        Clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;  // a node failed meanwhile, or the collection moved
    }
    if (!merged.ok()) return merged.status();
    if (!merged.value()) {
      ++round;
      continue;
    }
    hits.erase(hits.begin(),
               hits.begin() + static_cast<std::ptrdiff_t>(
                                  std::min<size_t>(offset, hits.size())));
    if (hits.size() > top_k) hits.resize(top_k);
    ++searches_;
    return hits;
  }
  return Status::Unavailable("timed out");
}

// ---------------------------------------------------------------------------
// The rest
// ---------------------------------------------------------------------------

Status ClusterCatalog::AskMembers(
    const std::string& name, Op op,
    const std::function<void(Reader&)>& each) const {
  for (int attempt = 0; attempt < kMaxTries; ++attempt) {
    const auto found = Lookup(name);
    if (!found.ok()) return found.status();
    const RecordPtr record = found.value();
    if (!record->info.configured()) {
      return Status::Unavailable("collection not configured");
    }
    Writer payload;
    Encode(*record, &payload);
    const std::vector<std::string> members = record->Members();
    const std::vector<Answer> answers = AskAll(
        op, payload.Take(), members, members.size(),
        Clock::now() + kMaintenanceTime, [&](const std::vector<Answer>& got) {
          return got.size() == members.size();
        });
    if (LearnFrom(answers)) continue;
    std::vector<std::string> done;
    for (const Answer& answer : answers) {
      if (answer.reply.ok()) {
        done.push_back(answer.node);
        Reader in(answer.reply.body);
        each(in);
      } else if (answer.reply.status.code() != StatusCode::kUnavailable) {
        return Failure({answer});
      }
    }
    // Nodes that are down do not count, as long as they are few.
    return Need(*record, Consistency::kQuorum).Met(done, done)
               ? Status::Ok()
               : Failure(answers);
  }
  return Status::Unavailable("too many changes at the same time; try again");
}

Status ClusterCatalog::Flush(const std::string& collection,
                             CatalogFlushStats* stats) {
  return AskMembers(collection, kFlush, [&](Reader& in) {
    const auto seconds = [&] { return std::bit_cast<double>(in.U64()); };
    const double flush = seconds();
    const double index = seconds();
    if (stats == nullptr) return;
    stats->memtable_flush_seconds =
        std::max(stats->memtable_flush_seconds, flush);
    stats->index_build_seconds = std::max(stats->index_build_seconds, index);
  });
}

Status ClusterCatalog::Compact(const std::string& collection) {
  return AskMembers(collection, kCompact, [](Reader&) {});
}

Status ClusterCatalog::ConfirmLayout(const std::string& collection,
                                     uint32_t layout) const {
  for (int attempt = 0; attempt < kMaxTries; ++attempt) {
    const auto found = Lookup(collection);
    if (!found.ok()) return found.status();
    const RecordPtr& record = found.value();
    if (record->info.layout < layout) {
      if (auto st = Refresh(); !st.ok()) return st;
      continue;
    }
    const Need need = Required(*record, Consistency::kEachQuorum);
    const auto enough = [&](const std::vector<Answer>& answers) {
      std::vector<std::string> confirmed;
      for (const Answer& answer : answers) {
        if (answer.reply.ok()) confirmed.push_back(answer.node);
      }
      return need.Met(confirmed, confirmed);
    };
    Writer payload;
    Encode(*record, &payload);
    const auto members = record->Members();
    const auto answers = AskAll(kState, payload.Take(), members, members.size(),
                                Deadline(), enough);
    if (LearnFrom(answers)) continue;
    if (enough(answers)) return Status::Ok();
    return Failure(answers);
  }
  return Status::Unavailable("the collection's layout is changing; try again");
}

Status ClusterCatalog::Export(const std::string& collection, uint32_t piece,
                              uint32_t pieces, uint32_t layout,
                              const RowSink& sink) const {
  if (piece >= pieces || pieces > kBuckets) {
    return Status::InvalidArgument("no such piece");
  }
  // The buckets by which copies are compared, in as many ranges.
  std::string bits(kBuckets / 8, '\0');
  for (size_t bucket = kBuckets * piece / pieces;
       bucket < kBuckets * (piece + 1) / pieces; ++bucket) {
    bits[bucket / 8] = static_cast<char>(
        static_cast<uint8_t>(bits[bucket / 8]) | (1u << (bucket % 8)));
  }
  for (int attempt = 0; attempt < kMaxTries; ++attempt) {
    const auto found = Lookup(collection);
    if (!found.ok()) return found.status();
    const RecordPtr record = found.value();
    if (!record->info.configured()) {
      return Status::Unavailable("collection not configured");
    }
    if (layout != 0 && record->info.layout != layout) {
      if (record->info.layout > layout) {
        return Status::Aborted("the collection is not at this generation");
      }
      // Replicas learn the export's fence from its record.
      if (auto st = Refresh(); !st.ok()) return st;
      continue;
    }
    Writer payload;
    Encode(*record, &payload);
    payload.U32(layout);
    payload.Bytes(bits);
    const std::vector<std::string> members = record->Members();
    const std::vector<Answer> answers =
        AskAll(kExport, payload.Take(), members, members.size(),
               Clock::now() + kExportTime, [&](const std::vector<Answer>& got) {
                 return got.size() == members.size();
               });
    if (LearnFrom(answers)) continue;
    struct Newest {
      RowStamp stamp;
      std::string holder;
    };
    std::unordered_map<RowId, Newest> newest;
    std::vector<std::string> whole;
    for (const Answer& answer : answers) {
      if (!answer.reply.ok()) continue;
      Reader in(answer.reply.body);
      if (in.Bool()) whole.push_back(answer.node);
      for (uint32_t n = in.Count(22); n > 0 && in.ok(); --n) {
        RowId id = in.String();
        RowStamp stamp;
        stamp.timestamp = in.U64();
        stamp.version = in.U64();
        (void)in.Bool();  // deletes are rows like others here
        (void)in.Bool();
        const auto [it, added] = newest.try_emplace(std::move(id));
        if (added || NewerThan(stamp, it->second.stamp)) {
          it->second = {stamp, answer.node};
        }
      }
      if (!in.Done()) return Status::Internal("malformed answer");
    }
    // Intersect both global and per-data-center quorums so copying retains
    // writes acknowledged at either level.
    if (!Required(*record, Consistency::kEachQuorum).Intersects(whole)) {
      return Failure(answers);
    }
    std::map<std::string, std::vector<RowId>> wanted;  // holder -> ids
    for (auto& [id, version] : newest) wanted[version.holder].push_back(id);
    for (const auto& [holder, ids] : wanted) {
      for (size_t begin = 0; begin < ids.size(); begin += kExportRows) {
        const auto first = ids.begin() + static_cast<std::ptrdiff_t>(begin);
        const auto last = ids.begin() + static_cast<std::ptrdiff_t>(std::min(
                                            begin + kExportRows, ids.size()));
        auto rows = FetchRows(*record, holder, {first, last},
                              Clock::now() + kExportTime, layout);
        if (!rows.ok()) return rows.status();
        if (auto st = sink(std::move(rows).value()); !st.ok()) return st;
      }
    }
    return Status::Ok();
  }
  return Status::Unavailable("too many changes at the same time; try again");
}

Result<CollectionStats> ClusterCatalog::Statistics(
    const std::string& collection) const {
  for (int attempt = 0; attempt < kMaxTries; ++attempt) {
    const auto found = Lookup(collection);
    if (!found.ok()) return found.status();
    const RecordPtr record = found.value();
    if (!record->info.configured()) {
      return Status::NotFound("collection not found");
    }
    const Need need(*record, Consistency::kOne);
    const auto whole = [](const Answer& answer) { return Whole(answer.reply); };
    Writer payload;
    Encode(*record, &payload);
    const auto [nodes, initial] = ReadOrder(*record, need);
    const std::vector<Answer> answers =
        AskAll(kStats, payload.Take(), nodes, initial, Deadline(),
               [&](const std::vector<Answer>& got) {
                 return std::any_of(got.begin(), got.end(), whole);
               });
    if (LearnFrom(answers)) continue;
    const auto answer = std::find_if(answers.begin(), answers.end(), whole);
    if (answer == answers.end()) return Failure(answers);
    Reader in(answer->reply.body);
    (void)in.Bool();
    CollectionStats stats;
    stats.dimension = record->info.dimension;
    stats.metric = record->info.metric;
    stats.vectors = record->info.vectors;
    for (size_t* value :
         {&stats.vectors_estimate, &stats.segments, &stats.memtable_rows,
          &stats.write_memory_bytes, &stats.compaction_backlog}) {
      *value = static_cast<size_t>(in.U64());
    }
    stats.idle_merge_pending = in.Bool();
    if (in.More()) stats.column_bytes = static_cast<size_t>(in.U64());
    return stats;
  }
  return Status::Unavailable("too many changes at the same time; try again");
}

std::vector<QueryInfo> ClusterCatalog::Queries(
    const std::string& client) const {
  Writer payload;
  payload.Bytes(client);
  const std::vector<std::string> nodes = MemberIds(*Topology());
  const std::vector<Answer> answers =
      AskAll(kQueries, payload.Take(), nodes, nodes.size(),
             Clock::now() + kPatience, [&](const std::vector<Answer>& got) {
               return got.size() == nodes.size();
             });
  std::vector<QueryInfo> out;
  for (const Answer& answer : answers) {
    if (!answer.reply.ok()) continue;
    Reader in(answer.reply.body);
    for (uint32_t n = in.Count(24); n > 0 && in.ok(); --n) {
      QueryInfo& query = out.emplace_back();
      query.id = in.String();
      query.client = in.String();
      query.collection = in.String();
      query.operation = in.String();
      query.running_ms = in.U64();
      query.node = answer.node;
    }
  }
  std::stable_sort(out.begin(), out.end(),
                   [](const QueryInfo& a, const QueryInfo& b) {
                     return a.running_ms > b.running_ms;
                   });
  return out;
}

size_t ClusterCatalog::StopQueries(const std::string& id,
                                   const std::string& client) const {
  Writer payload;
  payload.Bytes(id);
  payload.Bytes(client);
  const std::vector<std::string> nodes = MemberIds(*Topology());
  const std::vector<Answer> answers =
      AskAll(kStop, payload.Take(), nodes, nodes.size(),
             Clock::now() + kPatience, [&](const std::vector<Answer>& got) {
               return got.size() == nodes.size();
             });
  size_t stopped = 0;
  for (const Answer& answer : answers) {
    if (answer.reply.ok()) stopped += Reader(answer.reply.body).U64();
  }
  return stopped;
}

UsageStats ClusterCatalog::Usage() const {
  // Sizes are of the copies here, operations those that clients asked of this
  // node.
  UsageStats usage = local_->Usage();
  usage.upserts = upserts_.load();
  usage.deletes = deletes_.load();
  usage.searches = searches_.load();
  usage.gets = gets_.load();
  return usage;
}

Status ClusterCatalog::FlushAll(size_t* flushed) {
  return local_->FlushAll(flushed);
}

}  // namespace aster::cluster
