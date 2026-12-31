// What a node does for the others. Nothing here may ask another node, or two
// of them could wait for each other with all their threads.
//
// A request about a copy begins with the record of its collection. Admit lets
// it in if this node knows no later one, and the gate of the collection then
// keeps record and files as they are until the request is done.

#include <algorithm>
#include <bit>

#include "aster/cluster/cluster_catalog.h"
#include "aster/cluster/purge_bounds.h"
#include "aster/db/row_codec.h"

namespace aster::cluster {
namespace {

// About how much one answer with rows may hold.
constexpr size_t kMaxFetchBytes = 4u << 20;

Reply Refuse(Status status) { return {std::move(status), false, {}}; }
Reply Malformed() {
  return Refuse(Status::InvalidArgument("malformed request"));
}
Reply Answered(Writer& out) { return {Status::Ok(), false, out.Take()}; }

}  // namespace

void EncodeRows(const std::vector<Row>& rows, Writer* out) {
  out->U32(static_cast<uint32_t>(rows.size()));
  std::string bytes;
  for (const Row& row : rows) {
    bytes.clear();
    EncodeRow(row, &bytes);
    out->Bytes(bytes);
  }
}

Result<std::vector<Row>> DecodeRows(Reader* in) {
  std::vector<Row> rows;
  const uint32_t n = in->Count(4);
  rows.reserve(n);
  for (uint32_t i = 0; i < n; ++i) {
    auto row = DecodeRow(in->Bytes());
    if (!in->ok()) break;
    if (!row.ok()) return row.status();
    rows.push_back(std::move(row).value());
  }
  if (!in->ok()) return Status::Corruption("malformed rows");
  return rows;
}

void ClusterCatalog::Gate::Enter() {
  std::unique_lock lock(mu_);
  cv_.wait(lock, [&] { return !closed_; });
  ++inside_;
}

void ClusterCatalog::Gate::Leave() {
  std::lock_guard lock(mu_);
  if (--inside_ == 0) cv_.notify_all();
}

void ClusterCatalog::Gate::Close() {
  std::unique_lock lock(mu_);
  cv_.wait(lock, [&] { return !closed_; });
  closed_ = true;
  cv_.wait(lock, [&] { return inside_ == 0; });
}

void ClusterCatalog::Gate::Open() {
  std::lock_guard lock(mu_);
  closed_ = false;
  cv_.notify_all();
}

Reply ClusterCatalog::Handle(uint8_t op, std::string_view payload,
                             const std::string& from) const {
  // Anybody with the key may gossip and ask for records. A node that is not
  // a member asks to be added; only a member votes. The rest is for members.
  switch (op) {
    case kGossip:
      return Gossip(payload, from);
    case kRecords:
      return Records(payload);
    case kAdmit:
      return QueueJoin(payload, from);
    case kPrepare:
      return Prepare(payload, from);
    case kAccept:
      return Accept(payload, from);
    case kLearn: {
      Reader in(payload);
      const auto record = DecodeRecord(&in);
      if (!record.ok() || !in.Done()) return Malformed();
      if (auto st = AllowPushedLearn(record.value(), from); !st.ok()) {
        const RecordPtr known = Known(record.value().name);
        if (FindMember(*Topology(), self_) != nullptr &&
            (known == nullptr || record.value().seq > known->seq)) {
          NeedRecords();
        }
        return Refuse(st);
      }
      return Refuse(Learn(record.value(), /*sync_topology=*/true));
    }
    default:
      break;
  }
  if (auto st = Usable(); !st.ok()) return Refuse(st);
  if (from != self_ && FindMember(*Topology(), from) == nullptr) {
    return Refuse(Status::Unavailable("node " + from +
                                      " is not a member of the cluster"));
  }
  switch (op) {
    case kQueries: {
      Reader in(payload);
      const std::string client = in.String();
      if (!in.Done()) return Malformed();
      const std::vector<QueryInfo> list = queries_.List(client);
      Writer out;
      out.U32(static_cast<uint32_t>(list.size()));
      for (const QueryInfo& query : list) {
        out.Bytes(query.id);
        out.Bytes(query.client);
        out.Bytes(query.collection);
        out.Bytes(query.operation);
        out.U64(query.running_ms);
      }
      return Answered(out);
    }
    case kStop: {
      Reader in(payload);
      const std::string id = in.String();
      const std::string client = in.String();
      if (!in.Done()) return Malformed();
      Writer out;
      out.U64(queries_.Stop(id, client));
      return Answered(out);
    }
    default:
      return HandleCopy(op, Reader(payload), from);
  }
}

RecordPtr ClusterCatalog::TakeRecord(Reader* in) const {
  // Nearly always it is the one that this node knows, byte for byte.
  if (const RecordPtr known = Known(Reader(in->rest()).String());
      known != nullptr && in->rest().starts_with(known->wire)) {
    in->Skip(known->wire.size());
    return known;
  }
  auto record = DecodeRecord(in);
  return record.ok() ? std::make_shared<KnownRecord>(std::move(record).value())
                     : nullptr;
}

bool ClusterCatalog::Admit(const KnownRecord& record, const std::string& from,
                           Hold* hold, Reply* reply) const {
  {
    std::lock_guard lock(mu_);
    if (!joined_) {
      *reply = Refuse(
          Status::Unavailable("node " + self_ + " is joining the cluster"));
      return false;
    }
  }
  // A copy request is about one collection. The record has to be one this
  // node may learn from that sender; a jump is left to the records it asks
  // the voters for.
  if (record.is_topology()) {
    *reply = Malformed();
    return false;
  }
  if (auto st = AllowPushedLearn(record, from); !st.ok()) {
    const RecordPtr known = Known(record.name);
    if (FindMember(*Topology(), self_) != nullptr &&
        (known == nullptr || record.seq > known->seq)) {
      NeedRecords();
    }
    *reply = Refuse(st);
    return false;
  }
  // Does nothing unless the record is news. Before entering the gate, which it
  // may have to close.
  if (auto st = Learn(record); !st.ok()) {
    *reply = Refuse(Status::Unavailable("node " + self_ + ": " + st.message()));
    return false;
  }
  hold->Enter(GetEntry(record.name));
  {
    std::lock_guard lock(mu_);
    hold->record = hold->entry().known;
    hold->copy = hold->entry().copy;
  }
  // The sender has to go on with the later record.
  if (hold->record->LaterThan(record)) {
    Writer out;
    Encode(*hold->record, &out);
    *reply = {Status::Ok(), true, out.Take()};
    return false;
  }
  if (!hold->record->Has(self_) || !hold->copy.applied ||
      !hold->record->info.configured()) {
    *reply = Refuse(Status::Unavailable("node " + self_ +
                                        " does not have the collection yet"));
    return false;
  }
  return true;
}

Reply ClusterCatalog::ApplyRows(Hold& hold, Db& db, Reader& in,
                                bool limited) const {
  const Timestamp now = in.U64();  // rows with it were timed by the sender
  auto rows = DecodeRows(&in);
  if (!rows.ok() || !in.Done()) return Malformed();
  std::vector<RowId> timed;
  std::vector<RowStamp> stamps;
  std::vector<RowId> old_deletes;
  std::vector<RowStamp> delete_stamps;
  for (const Row& row : rows.value()) {
    if (now != 0 && row.timestamp == now) {
      timed.push_back(row.id);
      stamps.push_back(StampOf(row));
    }
    // Those that expire become deletes, on each node at its own time
    // (tla/AsterTombstones.tla).
    if ((row.tombstone || row.expires_at != 0) &&
        row.timestamp / 1000 + options_.tombstone_margin_ms <= WallMs()) {
      old_deletes.push_back(row.id);
      delete_stamps.push_back(StampOf(row));
    }
  }
  bool late = false;
  const std::vector<Db::RowState> had = db.States(old_deletes);
  for (size_t i = 0; i < had.size(); ++i) {
    late = late || !had[i].found || NewerThan(delete_stamps[i], had[i].stamp);
  }
  if (late) {
    // Other replicas may lack this delete although they were compared with
    // this one after its time. Before it is applied, as merges go on.
    std::lock_guard lock(mu_);
    hold.entry().late_tombstone = WallMs();
    bounds_->Set(hold.record->name, 0);
  }
  std::vector<Row> to_apply = std::move(rows).value();
  const Status st = limited ? db.UpsertBatch(std::move(to_apply))
                            : db.Merge(std::move(to_apply));
  if (!st.ok()) return Refuse(st);
  // Tells the coordinator if a row it timed lost against a newer version.
  Timestamp newer = 0;
  const std::vector<Db::RowState> states = db.States(timed);
  for (size_t i = 0; i < states.size(); ++i) {
    if (NewerThan(states[i].stamp, stamps[i])) {
      newer = std::max(newer, states[i].stamp.timestamp);
    }
  }
  Writer out;
  out.U64(newer);
  return Answered(out);
}

// What follows the record in a request -> the answer. `complete`: whether this
// copy may count for quorum reads.
//
// kWrite, kCopy, kGet, kSearch, kExport and kExportFetch first say which
// generation of the collection's layout the coordinator
// knows (CollectionInfo::layout; 0 = any). A copy whose record has a later one
// refuses with kAborted. The gate makes that and the request one step.
//
//   kState                  -> [complete][ready]
//   kWrite, kCopy, kMerge
//     [u64 now][rows]       -> [u64 timestamp of a newer version, or 0]
//   kGet [id]               -> [complete][no or one row]
//   kSearch [search]        -> [complete][hits]
//   kStates [ids]           -> n x [found][tombstone][timestamp][version]
//   kFlush, kCompact        -> [seconds of flush][of index build], as doubles
//   kStats                  -> [complete][5 x u64][merge pending][column bytes]
//   kDigest                 -> [complete] kBuckets x [u64 digest][u32 rows]
//   kList [bit per bucket]  -> n x [id][timestamp][version][tombstone]
//                                  [forgettable]
//   kExport [bit per bucket]-> [complete] and the same
//   kFetch, kExportFetch [ids] -> [u32 ids looked at][rows]
//   kDirty [node]           -> nothing
Reply ClusterCatalog::HandleCopy(uint8_t op, Reader in,
                                 const std::string& from) const {
  const RecordPtr record = TakeRecord(&in);
  if (record == nullptr) return Malformed();
  Hold hold;
  Reply reply;
  if (!Admit(*record, from, &hold, &reply)) return reply;
  const std::string& name = hold.record->name;
  if (op == kWrite || op == kCopy || op == kGet || op == kSearch ||
      op == kExport || op == kExportFetch) {
    const uint32_t layout = in.U32();
    if (layout != 0 && hold.record->info.layout > layout) {
      return Refuse(Status::Aborted("the parts of the collection changed"));
    }
  }
  if (op == kFlush || op == kCompact) {
    // These take long, and must not keep others from changing the record.
    hold.Leave();
    CatalogFlushStats stats;
    const Status st =
        op == kFlush ? local_->Flush(name, &stats) : local_->Compact(name);
    if (!st.ok()) return Refuse(st);
    Writer out;
    out.U64(std::bit_cast<uint64_t>(stats.memtable_flush_seconds));
    out.U64(std::bit_cast<uint64_t>(stats.index_build_seconds));
    return Answered(out);
  }
  // Released before `hold`, which keeps the collection from being dropped.
  const auto opened = local_->Open(name);
  if (!opened.ok()) return Refuse(Status::Internal(opened.status().message()));
  Db& db = *opened.value();
  Writer out;
  switch (op) {
    case kState:
      out.Bool(hold.copy.complete);
      out.Bool(hold.copy.ready);
      return Answered(out);
    case kWrite:
    case kMerge:
    case kCopy:
      return ApplyRows(hold, db, in, /*limited=*/op == kWrite);
    case kGet: {
      const RowId id = in.String();
      if (!in.Done()) return Malformed();
      out.Bool(hold.copy.complete);
      Row row = db.GetRaw(id);
      std::vector<Row> rows;
      if (!row.id.empty()) rows.push_back(std::move(row));
      EncodeRows(rows, &out);
      return Answered(out);
    }
    case kSearch: {
      SearchRequest request = DecodeSearch(&in);
      if (!in.Done()) return Malformed();
      const QueryRegistry::Running running = queries_.Begin(
          {request.query_id, request.client, name, "search", 0, {}},
          /*can_stop=*/true, /*part=*/true);
      request.cancel = running.cancel();
      const auto hits = db.TrySearch(request);
      if (!hits.ok()) return Refuse(hits.status());
      out.Bool(hold.copy.complete);
      Encode(hits.value(), &out);
      return Answered(out);
    }
    case kStates: {
      const std::vector<RowId> ids = DecodeNames(&in);
      if (!in.Done()) return Malformed();
      for (const Db::RowState& state : db.States(ids)) {
        out.Bool(state.found);
        out.Bool(state.tombstone);
        out.U64(state.stamp.timestamp);
        out.U64(state.stamp.version);
      }
      return Answered(out);
    }
    case kStats: {
      const auto stats = local_->Stats(name);
      if (!stats) return Refuse(Status::NotFound("collection not found"));
      out.Bool(hold.copy.complete);
      for (size_t value :
           {stats->vectors_estimate, stats->segments, stats->memtable_rows,
            stats->write_memory_bytes, stats->compaction_backlog}) {
        out.U64(value);
      }
      out.Bool(stats->idle_merge_pending);
      out.U64(stats->column_bytes);  // since level 1
      return Answered(out);
    }
    case kDigest:
      out.Bool(hold.copy.complete);
      for (const Bucket& bucket : DigestOf(db, bounds_->Get(name))) {
        out.U64(bucket.digest);
        out.U32(bucket.rows);
      }
      return Answered(out);
    case kList:
    case kExport: {
      const std::string_view bits = in.Bytes();
      if (!in.Done() || bits.size() != kBuckets / 8) return Malformed();
      if (op == kExport) out.Bool(hold.copy.complete);
      std::vector<bool> buckets(kBuckets);
      for (size_t i = 0; i < kBuckets; ++i) {
        buckets[i] = ((static_cast<uint8_t>(bits[i / 8]) >> (i % 8)) & 1) != 0;
      }
      const auto versions = VersionsOf(db, buckets, bounds_->Get(name));
      out.U32(static_cast<uint32_t>(versions.size()));
      for (const auto& [id, version] : versions) {
        out.Bytes(id);
        out.U64(version.stamp.timestamp);
        out.U64(version.stamp.version);
        out.Bool(version.tombstone);
        out.Bool(version.forgettable);
      }
      return Answered(out);
    }
    case kFetch:
    case kExportFetch: {
      const std::vector<RowId> ids = DecodeNames(&in);
      if (!in.Done()) return Malformed();
      std::vector<Row> rows;
      size_t bytes = 0;
      uint32_t looked_at = 0;
      for (const RowId& id : ids) {
        if (bytes >= kMaxFetchBytes) break;
        ++looked_at;
        Row row = db.GetRaw(id);
        if (row.id.empty()) continue;  // there is none
        bytes += row.vector.size() * sizeof(float) + row.metadata.size() +
                 row.fields.size() + row.id.size() + 64;
        rows.push_back(std::move(row));
      }
      out.U32(looked_at);
      EncodeRows(rows, &out);
      return Answered(out);
    }
    case kDirty: {
      const std::string node = in.String();
      if (!in.Done()) return Malformed();
      std::lock_guard lock(mu_);
      hold.entry().dirty.insert(node);
      return Answered(out);
    }
    default:
      return Refuse(Status::InvalidArgument("unknown request"));
  }
}

}  // namespace aster::cluster
