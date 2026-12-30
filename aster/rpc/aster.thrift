/**
 * Aster wire protocol (Apache Thrift IDL).
 *
 * This file is the single source of truth for the Thrift service and the
 * stubs of //clients:thrift_stubs. C++ stubs live in gen-cpp/ (see
 * scripts/regen-thrift-cpp.sh). The client libraries use HTTP instead.
 * Transport is framed TCP with optional TLS.
 *
 * Thrift IDL freeze (wire compatibility contract).
 * 1) Field IDs are part of the wire protocol. Never reuse an existing field
 *    ID for a different meaning.
 * 2) Wire-compatible (non-breaking) changes:
 *      - Add new OPTIONAL fields with new field IDs.
 *      - Add new enum values.
 *      - Add new RPC methods (clients that don't call them remain compatible).
 * 3) Wire-breaking changes (require MAJOR / new release tag for clients):
 *      - Change the type of an existing field.
 *      - Change requiredness/semantics of an existing field (including defaults).
 *      - Remove an existing field (after a deprecation window) or change its meaning.
 * 4) Versioning: the Thrift IDL MAJOR must match the product MAJOR shipped in
 *    VERSION (`X` in `vX.Y.Z`). This repo's current product MAJOR is `1`.
 */

namespace cpp aster.rpc
namespace py aster.rpc
namespace go aster.rpc
namespace rs aster_rpc
namespace java io.aster.rpc
namespace js aster_rpc

// IDL major version for wire-compat enforcement. There is no runtime negotiation
// in the RPC surface; clients must compile against a matching MAJOR.
const i32 ASTER_IDL_MAJOR = 1;

enum DistanceMetric {
  L2 = 0,
  DOT = 1,
  COSINE = 2,
}

enum ConsistencyLevel {
  ONE = 0,
  LOCAL_ONE = 1,
  QUORUM = 2,
  ALL = 3,
  LOCAL_QUORUM = 4,
  EACH_QUORUM = 5,
}

// Collection storage cache mode (docs/design.md). Safe online switch.
enum StorageMode {
  HOT = 0,   // RAM + local SSD (default)
  WARM = 1,  // Local index; mirror objects to object store
  COLD = 2,  // Object-store primary + local HNSW upper-layer pins
}

// Per-collection isolation (docs/design.md / Db::Options). Safe online.
enum IsolationLevel {
  SHARED = 0,     // Multi-tenant default; share node capacity
  DEDICATED = 1,  // Reserved-capacity hint for scheduling / SLA
}

struct VectorConfig {
  1: required i32 dimension,
  2: required DistanceMetric metric,
}

struct HnswConfig {
  1: optional i32 m = 16,
  2: optional i32 efConstruction = 128,
  3: optional i32 efSearchDefault = 64,
}

// Per-collection quotas. 0 / absent numeric fields mean unlimited.
struct ResourceLimits {
  1: optional i64 maxVectors = 0,
  2: optional i64 memoryBudgetBytes = 0,
  3: optional i32 maxQps = 0,
  4: optional i64 storageQuotaBytes = 0,
  5: optional IsolationLevel isolation = IsolationLevel.SHARED,
}

struct CollectionConfig {
  1: required string name,
  2: required VectorConfig vector,
  3: optional HnswConfig hnsw,
  4: optional i32 replicationFactor = 1,
  // Optional storage cache mode (default HOT when absent).
  5: optional StorageMode storageMode = StorageMode.HOT,
  // Optional per-collection resource limits + isolation.
  6: optional ResourceLimits resourceLimits,
  7: optional map<string, i32> datacenters,
  8: optional ConsistencyLevel writeConsistency,
  9: optional ConsistencyLevel readConsistency,
}

// Settings that can change while a collection is in use. Absent fields stay
// as they are.
struct CollectionUpdate {
  // 1 to 64. The change goes on after the call returns (docs/cluster.md).
  1: optional i32 virtualNodes,
  2: optional map<string, i32> datacenters,
  3: optional i32 replicationFactor,
  4: optional ConsistencyLevel writeConsistency,
  5: optional ConsistencyLevel readConsistency,
}

struct CollectionDescription {
  1: required string name,
  // The number that reads use.
  2: required i32 virtualNodes,
  // Set while the number changes: what it changes to.
  3: optional i32 resizingTo,
  4: optional map<string, i32> datacenters,
  5: optional i32 replicationFactor,
  6: optional ConsistencyLevel writeConsistency,
  7: optional ConsistencyLevel readConsistency,
}

struct Document {
  1: required string id,
  2: required binary vector,          // little-endian float32 array
  3: optional binary metadata,        // CBOR-encoded
  4: optional set<string> tags,
  5: optional i64 timestampMicros,    // assigned by coordinator if absent
}

struct SearchRequest {
  1: required string collection,
  2: required binary vector,
  3: optional i32 topK = 10,
  4: optional i32 efSearch,           // collection default if absent
  5: optional set<string> tags,
  6: optional ConsistencyLevel consistency = ConsistencyLevel.ONE,
}

struct SearchHit {
  1: required string id,
  2: required double score,
  3: optional binary metadata,
}

struct SearchResponse {
  1: required list<SearchHit> hits,
}

exception AsterError {
  1: required i32 code,
  2: required string message,
}

service Aster {
  // Collection lifecycle:
  //   createCollection: create durable placeholder (dimension/metric unknown yet)
  //   configureCollection: provide vector config, then collection becomes usable
  void createCollection(1: string name) throws (1: AsterError e),
  void configureCollection(1: CollectionConfig config) throws (1: AsterError e),
  void dropCollection(1: string name) throws (1: AsterError e),
  CollectionDescription updateCollection(1: string name,
                                         2: CollectionUpdate changes)
      throws (1: AsterError e),
  CollectionDescription describeCollection(1: string name)
      throws (1: AsterError e),

  void upsert(1: string collection, 2: Document doc,
              3: ConsistencyLevel consistency) throws (1: AsterError e),
  Document get(1: string collection, 2: string id,
               3: ConsistencyLevel consistency) throws (1: AsterError e),
  void remove(1: string collection, 2: string id,
              3: ConsistencyLevel consistency) throws (1: AsterError e),

  SearchResponse search(1: SearchRequest req) throws (1: AsterError e),
}
