package dev.asterdb;

import java.util.Map;

/**
 * The configuration of a collection. A limit of 0 means unlimited. Aster Cloud and servers before
 * 1.6.0 do not report the settings, which are then 0.
 *
 * @param hnswEfSearch used by searches that give none
 * @param memoryBudgetBytes for writes that are not on disk yet
 * @param maxQps searches per second
 * @param storageQuotaBytes for the vectors: count x dimension x 4 bytes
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
    long storageQuotaBytes) {

  static CollectionInfo of(Map<?, ?> json) {
    return new CollectionInfo(
        (String) json.get("name"),
        (int) Json.number(json, "dimension"),
        Metric.of((String) json.get("metric")),
        (int) Json.number(json, "hnsw_m"),
        (int) Json.number(json, "hnsw_ef_construction"),
        (int) Json.number(json, "hnsw_ef_search"),
        Json.number(json, "max_vectors"),
        Json.number(json, "memory_budget_bytes"),
        Json.number(json, "max_qps"),
        Json.number(json, "storage_quota_bytes"));
  }
}
