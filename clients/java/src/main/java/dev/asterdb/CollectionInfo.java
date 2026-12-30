package dev.asterdb;

import java.time.Duration;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * The configuration of a collection. A limit of 0 means unlimited. Aster Cloud and servers before
 * 1.6.0 do not report the settings, which are then 0.
 *
 * <p>With named {@code vectors}, those have the metric, index, encoding and the {@code hnsw} and
 * {@code ivf} settings. Here they are then {@code UNKNOWN} and 0.
 *
 * <p>A collection with columns only has no vectors: then these are {@code UNKNOWN} and 0 too.
 *
 * @param dimension with named vectors, the total
 * @param hnswEfSearch used by searches that give none
 * @param memoryBudgetBytes for writes that are not on disk yet
 * @param maxQps searches per second
 * @param storageQuotaBytes for the vectors: count x dimension x 4 bytes
 * @param ivfLists 0 if the server chooses
 * @param ivfProbes used by searches that give none; 0 if the server chooses
 * @param vectors the named vectors; empty if documents have a single vector
 * @param replicationFactor how many nodes have a copy; 0 without a cluster
 * @param writeConsistency how many copies a write waits for
 * @param readConsistency how many copies a read or a search asks
 * @param replicas the nodes that have a copy; empty without a cluster
 * @param moving whether copies are being moved to other nodes
 * @param columns what documents can have values in, in the order of the server
 * @param ttl after this time new documents vanish that do not say otherwise; zero: never
 * @param virtualNodes the parts that each find their own nodes
 * @param resizingTo target part count during a resize, or 0
 * @param datacenters explicit copy counts by data center
 */
public record CollectionInfo(
    String name,
    int dimension,
    Metric metric,
    int hnswM,
    int hnswEfConstruction,
    int hnswEfSearch,
    long maxVectors,
    long memoryBudgetBytes,
    long maxQps,
    long storageQuotaBytes,
    Index index,
    Encoding encoding,
    int ivfLists,
    int ivfProbes,
    Map<String, VectorInfo> vectors,
    int replicationFactor,
    Consistency writeConsistency,
    Consistency readConsistency,
    List<String> replicas,
    boolean moving,
    Map<String, ColumnInfo> columns,
    Duration ttl,
    int virtualNodes,
    int resizingTo,
    Map<String, Integer> datacenters) {

  /** Copies the vectors, the replicas and the columns. */
  public CollectionInfo {
    vectors = Map.copyOf(vectors);
    replicas = List.copyOf(replicas);
    columns = Collections.unmodifiableMap(new LinkedHashMap<>(columns));
    datacenters = Map.copyOf(datacenters);
  }

  /** A collection with no active resize. */
  public CollectionInfo(
      String name,
      int dimension,
      Metric metric,
      int hnswM,
      int hnswEfConstruction,
      int hnswEfSearch,
      long maxVectors,
      long memoryBudgetBytes,
      long maxQps,
      long storageQuotaBytes,
      Index index,
      Encoding encoding,
      int ivfLists,
      int ivfProbes,
      Map<String, VectorInfo> vectors,
      int replicationFactor,
      Consistency writeConsistency,
      Consistency readConsistency,
      List<String> replicas,
      boolean moving,
      Map<String, ColumnInfo> columns,
      Duration ttl,
      int virtualNodes) {
    this(
        name,
        dimension,
        metric,
        hnswM,
        hnswEfConstruction,
        hnswEfSearch,
        maxVectors,
        memoryBudgetBytes,
        maxQps,
        storageQuotaBytes,
        index,
        encoding,
        ivfLists,
        ivfProbes,
        vectors,
        replicationFactor,
        writeConsistency,
        readConsistency,
        replicas,
        moving,
        columns,
        ttl,
        virtualNodes,
        0,
        Map.of());
  }

  /** A collection without columns. */
  public CollectionInfo(
      String name,
      int dimension,
      Metric metric,
      int hnswM,
      int hnswEfConstruction,
      int hnswEfSearch,
      long maxVectors,
      long memoryBudgetBytes,
      long maxQps,
      long storageQuotaBytes,
      Index index,
      Encoding encoding,
      int ivfLists,
      int ivfProbes,
      Map<String, VectorInfo> vectors,
      int replicationFactor,
      Consistency writeConsistency,
      Consistency readConsistency,
      List<String> replicas,
      boolean moving) {
    this(
        name,
        dimension,
        metric,
        hnswM,
        hnswEfConstruction,
        hnswEfSearch,
        maxVectors,
        memoryBudgetBytes,
        maxQps,
        storageQuotaBytes,
        index,
        encoding,
        ivfLists,
        ivfProbes,
        vectors,
        replicationFactor,
        writeConsistency,
        readConsistency,
        replicas,
        moving,
        Map.of(),
        Duration.ZERO,
        1);
  }

  /** A collection of a server that is not in a cluster. */
  public CollectionInfo(
      String name,
      int dimension,
      Metric metric,
      int hnswM,
      int hnswEfConstruction,
      int hnswEfSearch,
      long maxVectors,
      long memoryBudgetBytes,
      long maxQps,
      long storageQuotaBytes,
      Index index,
      Encoding encoding,
      int ivfLists,
      int ivfProbes,
      Map<String, VectorInfo> vectors) {
    this(
        name,
        dimension,
        metric,
        hnswM,
        hnswEfConstruction,
        hnswEfSearch,
        maxVectors,
        memoryBudgetBytes,
        maxQps,
        storageQuotaBytes,
        index,
        encoding,
        ivfLists,
        ivfProbes,
        vectors,
        0,
        Consistency.UNKNOWN,
        Consistency.UNKNOWN,
        List.of(),
        false);
  }

  /** A collection with the default index and encoding. */
  public CollectionInfo(
      String name,
      int dimension,
      Metric metric,
      int hnswM,
      int hnswEfConstruction,
      int hnswEfSearch,
      long maxVectors,
      long memoryBudgetBytes,
      long maxQps,
      long storageQuotaBytes) {
    this(
        name,
        dimension,
        metric,
        hnswM,
        hnswEfConstruction,
        hnswEfSearch,
        maxVectors,
        memoryBudgetBytes,
        maxQps,
        storageQuotaBytes,
        Index.HNSW,
        Encoding.FLOAT32,
        0,
        0,
        Map.of());
  }

  static CollectionInfo of(Map<?, ?> json) {
    Map<String, VectorInfo> vectors = new LinkedHashMap<>();
    if (json.get("vectors") instanceof Map<?, ?> named) {
      named.forEach((name, vector) -> vectors.put((String) name, VectorInfo.of((Map<?, ?>) vector)));
    }
    // Servers before 1.7.0 have only these and do not report them.
    boolean older =
        vectors.isEmpty() && !json.containsKey("index") && !json.containsKey("columns");
    Map<String, ColumnInfo> columns = new LinkedHashMap<>();
    if (json.get("columns") instanceof Map<?, ?> named) {
      named.forEach((name, column) -> columns.put((String) name, ColumnInfo.of((Map<?, ?>) column)));
    }
    Map<String, Integer> datacenters = new LinkedHashMap<>();
    if (json.get("datacenters") instanceof Map<?, ?> copies) {
      for (Object name : copies.keySet()) {
        String datacenter = (String) name;
        datacenters.put(datacenter, (int) Json.number(copies, datacenter));
      }
    }
    return new CollectionInfo(
        (String) json.get("name"),
        (int) Json.number(json, "dimension"),
        Json.constant(json, "metric", Metric.UNKNOWN),
        (int) Json.number(json, "hnsw_m"),
        (int) Json.number(json, "hnsw_ef_construction"),
        (int) Json.number(json, "hnsw_ef_search"),
        Json.number(json, "max_vectors"),
        Json.number(json, "memory_budget_bytes"),
        Json.number(json, "max_qps"),
        Json.number(json, "storage_quota_bytes"),
        older ? Index.HNSW : Json.constant(json, "index", Index.UNKNOWN),
        older ? Encoding.FLOAT32 : Json.constant(json, "encoding", Encoding.UNKNOWN),
        (int) Json.number(json, "ivf_lists"),
        (int) Json.number(json, "ivf_probes"),
        vectors,
        (int) Json.number(json, "replication_factor"),
        Json.constant(json, "write_consistency", Consistency.UNKNOWN),
        Json.constant(json, "read_consistency", Consistency.UNKNOWN),
        json.get("replicas") instanceof List<?> list
            ? list.stream().map(String.class::cast).toList()
            : List.of(),
        Boolean.TRUE.equals(json.get("moving")),
        columns,
        Duration.ofSeconds(Json.number(json, "ttl_seconds")),
        (int) Math.max(1, Json.number(json, "virtual_nodes")),
        (int) Json.number(json, "resizing_to"),
        datacenters);
  }
}
