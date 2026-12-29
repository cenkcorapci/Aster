package dev.asterdb;

import java.util.Map;

/**
 * The configuration of a named vector. The {@code hnsw} settings are 0 unless it has that index,
 * and so are the {@code ivf} ones, also when the server chooses them.
 */
public record VectorInfo(
    int dimension,
    Metric metric,
    Index index,
    Encoding encoding,
    int hnswM,
    int hnswEfConstruction,
    int hnswEfSearch,
    int ivfLists,
    int ivfProbes) {

  static VectorInfo of(Map<?, ?> json) {
    return new VectorInfo(
        (int) Json.number(json, "dimension"),
        Json.constant(json, "metric", Metric.UNKNOWN),
        Json.constant(json, "index", Index.UNKNOWN),
        Json.constant(json, "encoding", Encoding.UNKNOWN),
        (int) Json.number(json, "hnsw_m"),
        (int) Json.number(json, "hnsw_ef_construction"),
        (int) Json.number(json, "hnsw_ef_search"),
        (int) Json.number(json, "ivf_lists"),
        (int) Json.number(json, "ivf_probes"));
  }
}
