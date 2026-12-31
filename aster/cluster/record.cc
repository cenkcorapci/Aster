// In searches and hits, later additions are at the end and left out when they
// say nothing, so that nodes of an older release can still read them.

#include "aster/cluster/record.h"

#include <algorithm>
#include <utility>

#include "aster/cluster/membership.h"
#include "aster/server/catalog.h"

namespace aster::cluster {

bool Contains(const std::vector<std::string>& nodes, const std::string& node) {
  return std::find(nodes.begin(), nodes.end(), node) != nodes.end();
}

std::vector<std::string> Record::Members() const {
  std::vector<std::string> members = replicas;
  for (const std::string& node : target) {
    if (!Contains(members, node)) members.push_back(node);
  }
  return members;
}

CollectionInfo Record::Info() const {
  CollectionInfo out = info;
  out.replicas = replicas;
  out.moving = moving();
  return out;
}

void EncodeNames(const std::vector<std::string>& names, Writer* out) {
  out->U32(static_cast<uint32_t>(names.size()));
  for (const std::string& name : names) out->Bytes(name);
}

std::vector<std::string> DecodeNames(Reader* in) {
  std::vector<std::string> names(in->Count(4));
  for (std::string& name : names) name = in->String();
  return names;
}

void Encode(const Record& record, Writer* out) {
  out->Bytes(record.name);
  out->U64(record.seq);
  out->U64(record.incarnation);
  out->U64(record.stage);
  out->U64(record.change);
  out->Bool(record.dropped);
  EncodeNames(record.replicas, out);
  EncodeNames(record.target, out);
  out->U32(static_cast<uint32_t>(record.replica_datacenters.size()));
  for (const auto& [node, datacenter] : record.replica_datacenters) {
    out->Bytes(node);
    out->Bytes(datacenter);
  }
  if (record.is_topology()) {
    out->U32(static_cast<uint32_t>(record.topology.size()));
    for (const Member& member : record.topology) {
      out->Bytes(member.id);
      out->Bytes(member.datacenter);
      out->Bytes(member.rack);
      out->Bytes(member.address);
      out->U8(static_cast<uint8_t>(member.state));
      out->Bool(member.voter);
    }
    out->Bool(record.settled);
    EncodeNames(record.previous_voters, out);
  }
  const Replication& replication = record.info.replication;
  out->U32(replication.factor);
  out->U8(
      static_cast<uint8_t>(replication.write.value_or(Consistency::kQuorum)));
  out->U8(
      static_cast<uint8_t>(replication.read.value_or(Consistency::kQuorum)));
  out->U32(static_cast<uint32_t>(replication.datacenters.size()));
  for (const auto& [datacenter, copies] : replication.datacenters) {
    out->Bytes(datacenter);
    out->U32(copies);
  }
  // The topology has no collection info.
  out->Bytes(record.dropped || record.seq == 0 || record.is_topology()
                 ? std::string()
                 : Catalog::ToLine(record.info));
}

Result<Record> DecodeRecord(Reader* in) {
  Record record;
  record.name = in->String();
  record.seq = in->U64();
  record.incarnation = in->U64();
  record.stage = in->U64();
  record.change = in->U64();
  record.dropped = in->Bool();
  record.replicas = DecodeNames(in);
  record.target = DecodeNames(in);
  bool members_ok = true;
  for (uint32_t count = in->Count(8); count > 0 && in->ok(); --count) {
    std::string node = in->String();
    std::string datacenter = in->String();
    members_ok &= record.Has(node) && Catalog::ValidateName(node).ok() &&
                  Catalog::ValidateName(datacenter).ok() &&
                  record.replica_datacenters
                      .emplace(std::move(node), std::move(datacenter))
                      .second;
  }
  members_ok &= record.replica_datacenters.size() == record.Members().size();
  if (record.is_topology()) {
    // Four lengths, the state and the flag.
    record.topology.resize(in->Count(18));
    const std::string* before = nullptr;
    for (Member& member : record.topology) {
      member.id = in->String();
      // Sorted, and none twice.
      members_ok = members_ok && (before == nullptr || *before < member.id);
      before = &member.id;
      member.datacenter = in->String();
      member.rack = in->String();
      member.address = in->String();
      const uint8_t state = in->U8();
      member.voter = in->Bool();
      members_ok =
          members_ok && state >= 1 && state <= 2 &&
          Catalog::ValidateName(member.id).ok() &&
          Catalog::ValidateName(member.datacenter).ok() &&
          Catalog::ValidateName(member.rack).ok() &&
          (member.address.empty() || ParseAddress(member.address).ok());
      member.state = static_cast<MemberState>(state);
    }
    record.settled = in->Bool();
    record.previous_voters = DecodeNames(in);
    members_ok =
        members_ok &&
        std::is_sorted(record.previous_voters.begin(),
                       record.previous_voters.end()) &&
        std::adjacent_find(record.previous_voters.begin(),
                           record.previous_voters.end()) ==
            record.previous_voters.end() &&
        std::all_of(record.previous_voters.begin(),
                    record.previous_voters.end(), [](const std::string& id) {
                      return Catalog::ValidateName(id).ok();
                    });
  }
  Replication replication;
  replication.factor = in->U32();
  const uint8_t write = in->U8();
  const uint8_t read = in->U8();
  bool datacenters_ok = true;
  for (uint32_t count = in->Count(8); count > 0 && in->ok(); --count) {
    std::string datacenter = in->String();
    const uint32_t copies = in->U32();
    datacenters_ok &=
        replication.datacenters.emplace(std::move(datacenter), copies).second;
  }
  const std::string line = in->String();
  constexpr auto kLast = static_cast<uint8_t>(Consistency::kEachQuorum);
  for (const std::string& id : record.replicas) {
    members_ok = members_ok && Catalog::ValidateName(id).ok();
  }
  for (const std::string& id : record.target) {
    members_ok = members_ok && Catalog::ValidateName(id).ok();
  }
  for (const auto& [datacenter, copies] : replication.datacenters) {
    datacenters_ok =
        datacenters_ok && Catalog::ValidateName(datacenter).ok() && copies > 0;
  }
  if (!in->ok() || write > kLast || read > kLast || !members_ok ||
      !datacenters_ok || !Catalog::CheckReplication(&replication).ok() ||
      (!record.is_topology() && !Catalog::ValidateName(record.name).ok())) {
    return Status::Corruption("malformed collection record");
  }
  if (!line.empty()) {
    auto info = Catalog::FromLine(line);
    if (!info.ok()) return info.status();
    record.info = std::move(info).value();
    if (record.info.name != record.name) {
      return Status::Corruption("malformed collection record");
    }
  }
  replication.write = static_cast<Consistency>(write);
  replication.read = static_cast<Consistency>(read);
  record.info.name = record.name;
  record.info.replication = replication;
  return record;
}

KnownRecord::KnownRecord(Record record) : Record(std::move(record)) {
  Writer out;
  Encode(static_cast<const Record&>(*this), &out);
  wire = out.Take();
  if (!info.configured()) return;
  if (auto made = Catalog::ShapeOf(info); made.ok()) {
    shape = std::make_shared<const CollectionShape>(std::move(made).value());
  }
}

namespace {

void EncodeVector(const std::vector<float>& vector, Writer* out) {
  out->U32(static_cast<uint32_t>(vector.size()));
  for (float x : vector) out->F32(x);
}

std::vector<float> DecodeVector(Reader* in) {
  std::vector<float> vector(in->Count(4));
  for (float& x : vector) x = in->F32();
  return vector;
}

}  // namespace

void Encode(const SearchRequest& request, Writer* out) {
  EncodeVector(request.vector, out);
  out->U32(request.top_k);
  out->U32(request.ef_search);
  out->U32(request.probes);
  EncodeNames({request.tags.begin(), request.tags.end()}, out);
  out->U32(static_cast<uint32_t>(request.fields.size()));
  for (const FieldQuery& field : request.fields) {
    out->Bytes(field.field);
    EncodeVector(field.vector, out);
    out->F32(field.weight);
  }
  out->U8(static_cast<uint8_t>(request.fusion));
  out->Bytes(request.exclude);
  out->Bool(request.min_score.has_value());
  out->F32(request.min_score.value_or(0.0f));
  // Since 1.9. Left out if there is nothing to say, for nodes before that.
  if (request.match.empty() && request.columns.empty() &&
      request.query_id.empty() && !request.fast_tags) {
    return;
  }
  out->F32(request.weight);
  out->U32(static_cast<uint32_t>(request.match.size()));
  for (const MatchQuery& query : request.match) {
    out->Bytes(query.column);
    out->Bytes(query.text);
    out->U32(static_cast<uint32_t>(query.indices.size()));
    for (const uint32_t index : query.indices) out->U32(index);
    EncodeVector(query.values, out);
    out->F32(query.weight);
    out->Bool(query.all);
  }
  EncodeNames(request.columns, out);
  out->U64(request.max_column_bytes);
  out->Bytes(request.query_id);
  out->Bytes(request.client);
  // Since 1.10, which older nodes reject.
  if (request.fast_tags) out->Bool(true);
}

SearchRequest DecodeSearch(Reader* in) {
  SearchRequest request;
  request.vector = DecodeVector(in);
  request.top_k = in->U32();
  request.ef_search = in->U32();
  request.probes = in->U32();
  for (std::string& tag : DecodeNames(in)) request.tags.insert(std::move(tag));
  // Counts are checked against the smallest size of an element, so that a
  // damaged one cannot make this allocate much: here two lengths and a weight.
  request.fields.resize(in->Count(12));
  for (FieldQuery& field : request.fields) {
    field.field = in->String();
    field.vector = DecodeVector(in);
    field.weight = in->F32();
  }
  request.fusion = in->U8() == static_cast<uint8_t>(Fusion::kRank)
                       ? Fusion::kRank
                       : Fusion::kScore;
  request.exclude = in->String();
  const bool has_min_score = in->Bool();
  const float min_score = in->F32();
  if (has_min_score) request.min_score = min_score;
  if (!in->More()) return request;
  request.weight = in->F32();
  request.match.resize(in->Count(21));
  for (MatchQuery& query : request.match) {
    query.column = in->String();
    query.text = in->String();
    query.indices.resize(in->Count(4));
    for (uint32_t& index : query.indices) index = in->U32();
    query.values = DecodeVector(in);
    query.weight = in->F32();
    query.all = in->Bool();
  }
  request.columns = DecodeNames(in);
  request.max_column_bytes = in->U64();
  request.query_id = in->String();
  request.client = in->String();
  if (in->More()) request.fast_tags = in->Bool();
  return request;
}

void Encode(const std::vector<SearchHit>& hits, Writer* out) {
  out->U32(static_cast<uint32_t>(hits.size()));
  for (const SearchHit& hit : hits) {
    out->Bytes(hit.id);
    out->F32(hit.score);
    out->U64(hit.stamp.timestamp);
    out->U64(hit.stamp.version);
    out->U32(static_cast<uint32_t>(hit.field_scores.size()));
    for (const FieldScore& field : hit.field_scores) {
      out->Bytes(field.field);
      out->F32(field.score);
    }
  }
  // Since 1.9: columns, which only requests since then ask for.
  if (std::none_of(hits.begin(), hits.end(),
                   [](const SearchHit& hit) { return !hit.fields.empty(); })) {
    return;
  }
  for (const SearchHit& hit : hits) out->Bytes(hit.fields);
}

std::vector<SearchHit> DecodeHits(Reader* in) {
  std::vector<SearchHit> hits(in->Count(28));
  for (SearchHit& hit : hits) {
    hit.id = in->String();
    hit.score = in->F32();
    hit.stamp.timestamp = in->U64();
    hit.stamp.version = in->U64();
    hit.field_scores.resize(in->Count(8));
    for (FieldScore& field : hit.field_scores) {
      field.field = in->String();
      field.score = in->F32();
    }
  }
  if (!in->More()) return hits;
  for (SearchHit& hit : hits) hit.fields = in->String();
  return hits;
}

}  // namespace aster::cluster
