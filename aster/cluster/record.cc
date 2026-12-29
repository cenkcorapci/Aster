#include "aster/cluster/record.h"

#include <algorithm>
#include <utility>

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
  const Replication& replication = record.info.replication;
  out->U32(replication.factor);
  out->U8(static_cast<uint8_t>(replication.write.value_or(Consistency::kQuorum)));
  out->U8(static_cast<uint8_t>(replication.read.value_or(Consistency::kQuorum)));
  out->Bytes(record.dropped || record.seq == 0 ? std::string()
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
  Replication replication;
  replication.factor = in->U32();
  const uint8_t write = in->U8();
  const uint8_t read = in->U8();
  const std::string line = in->String();
  if (!in->ok() || write > 2 || read > 2 ||
      !Catalog::ValidateName(record.name).ok()) {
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
}

SearchRequest DecodeSearch(Reader* in) {
  SearchRequest request;
  request.vector = DecodeVector(in);
  request.top_k = in->U32();
  request.ef_search = in->U32();
  request.probes = in->U32();
  for (std::string& tag : DecodeNames(in)) request.tags.insert(std::move(tag));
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
  return hits;
}

}  // namespace aster::cluster
