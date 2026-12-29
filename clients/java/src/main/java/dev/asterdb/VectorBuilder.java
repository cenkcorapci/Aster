package dev.asterdb;

import java.util.LinkedHashMap;
import java.util.Map;

/** Configures a named vector; from {@link CollectionBuilder#vector}. */
public final class VectorBuilder {
  final Map<String, Object> settings = new LinkedHashMap<>();

  VectorBuilder(int dimension) {
    set("dimension", dimension);
  }

  private VectorBuilder set(String name, Object value) {
    settings.put(name, value);
    return this;
  }

  /** Default {@link Metric#COSINE}. */
  public VectorBuilder metric(Metric metric) {
    return set("metric", metric);
  }

  /** Default {@link Index#HNSW}. */
  public VectorBuilder index(Index index) {
    return set("index", index);
  }

  /** Default {@link Encoding#FLOAT32}. */
  public VectorBuilder encoding(Encoding encoding) {
    return set("encoding", encoding);
  }

  /** Links per node of the search graph. Default: the collection's. */
  public VectorBuilder hnswM(int links) {
    return set("hnsw_m", links);
  }

  /** Effort of building the search graph. Default: the collection's. */
  public VectorBuilder hnswEfConstruction(int ef) {
    return set("hnsw_ef_construction", ef);
  }

  /** {@link Query#efSearch} of searches that give none. Default: the collection's. */
  public VectorBuilder hnswEfSearch(int ef) {
    return set("hnsw_ef_search", ef);
  }

  /** Groups per segment of an {@link Index#IVF} index. Default: the collection's. */
  public VectorBuilder ivfLists(int lists) {
    return set("ivf_lists", lists);
  }

  /** {@link Query#probes} of searches that give none. Default: the collection's. */
  public VectorBuilder ivfProbes(int lists) {
    return set("ivf_probes", lists);
  }
}
