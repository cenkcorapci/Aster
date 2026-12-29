package dev.asterdb;

import java.util.LinkedHashMap;
import java.util.Map;

/**
 * The configuration of a collection. A limit of 0 means unlimited. Aster Cloud and servers before
 * 1.6.0 do not report the settings, which are then 0.
 *
 * <p>With named {@code vectors}, those have the metric, index, encoding and the {@code hnsw} and
 * {@code ivf} settings. Here they are then {@code UNKNOWN} and 0.
 *
 * @param dimension with named vectors, the total
 * @param hnswEfSearch used by searches that give none
 * @param memoryBudgetBytes for writes that are not on disk yet
 * @param maxQps searches per second
 * @param storageQuotaBytes for the vectors: count x dimension x 4 bytes
 * @param ivfLists 0 if the server chooses
 * @param ivfProbes used by searches that give none; 0 if the server chooses
 * @param vectors the named vectors; empty if documents have a single vector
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
    Map<String, VectorInfo> vectors) {

  /** Copies the vectors. */
  public CollectionInfo {
    vectors = Map.copyOf(vectors);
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
    boolean older = vectors.isEmpty() && !json.containsKey("index");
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
        vectors);
  }
}
