#pragma once

// The record of a collection that the nodes agree on, and how it, searches and
// hits are written for other nodes (wire.h). Used by all of aster/cluster. See
// docs/consistency.md, "Why collections can move while in use".

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "aster/cluster/wire.h"
#include "aster/core/status.h"
#include "aster/server/collection_store.h"

namespace aster::cluster {

// More than half.
inline size_t Quorum(size_t nodes) { return nodes / 2 + 1; }
// So many nodes that at least one of every quorum is among them.
inline size_t Quota(size_t nodes) { return nodes - Quorum(nodes) + 1; }

bool Contains(const std::vector<std::string>& nodes, const std::string& node);

// What all nodes know of a collection. Changes only by compare-and-set on a
// majority of the nodes (schema.cc), so there is one history of it.
struct Record {
  std::string name;
  uint64_t seq = 0;          // +1 at every change; 0 = there was none
  uint64_t incarnation = 0;  // +1 whenever the collection is created
  // +1 when a move to other nodes begins and when it ends: the stage of
  // tla/AsterCluster.tla.
  uint64_t stage = 0;
  uint64_t change = 0;  // random, to recognize one's own change
  bool dropped = false;
  CollectionInfo info;
  std::vector<std::string> replicas;  // nodes that have it
  std::vector<std::string> target;    // where it is being copied to, if it is

  bool exists() const { return seq > 0 && !dropped; }
  bool moving() const { return !target.empty(); }
  // The nodes that must have a quorum of what is written.
  const std::vector<std::string>& next() const {
    return moving() ? target : replicas;
  }
  // Those of replicas and target.
  std::vector<std::string> Members() const;
  bool Has(const std::string& node) const {
    return !dropped && (Contains(replicas, node) || Contains(target, node));
  }
  // Whether the nodes that hold it, or the collection, are later ones.
  bool LaterThan(const Record& other) const {
    return incarnation != other.incarnation ? incarnation > other.incarnation
                                            : stage > other.stage;
  }
  // As clients see it.
  CollectionInfo Info() const;
};

// DecodeRecord checks what it reads: kCorruption if it is malformed.
void Encode(const Record& record, Writer* out);
Result<Record> DecodeRecord(Reader* in);

// A record that does not change any more, with what every request needs of it.
struct KnownRecord : Record {
  explicit KnownRecord(Record record);
  std::string wire;                              // encoded
  std::shared_ptr<const CollectionShape> shape;  // null if not configured
};
using RecordPtr = std::shared_ptr<const KnownRecord>;
inline void Encode(const KnownRecord& record, Writer* out) {
  out->Raw(record.wire);
}

void EncodeNames(const std::vector<std::string>& names, Writer* out);
std::vector<std::string> DecodeNames(Reader* in);

// These decoders check nothing themselves: ask the Reader afterwards. `like`
// and `offset` are not sent; the coordinator resolves them.
void Encode(const SearchRequest& request, Writer* out);
SearchRequest DecodeSearch(Reader* in);
void Encode(const std::vector<SearchHit>& hits, Writer* out);
std::vector<SearchHit> DecodeHits(Reader* in);

}  // namespace aster::cluster
