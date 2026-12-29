package dev.asterdb;

import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.CompletableFuture;
import java.util.function.Consumer;

/**
 * Creates a collection; from {@link AsterClient#newCollection}. It needs a {@link #dimension}, or
 * named vectors:
 *
 * <pre>{@code
 * aster.newCollection("shop")
 *     .vector("title", 384)
 *     .vector("image", 512, v -> v.metric(Metric.L2).index(Index.IVF))
 *     .create();
 * }</pre>
 */
public final class CollectionBuilder extends SettingsBuilder<CollectionBuilder> {
  private final Collection collection;
  private final Map<String, Object> vectors = new LinkedHashMap<>();

  CollectionBuilder(Collection collection) {
    this.collection = collection;
  }

  /** The length of every vector. Required, unless the vectors are named. */
  public CollectionBuilder dimension(int dimension) {
    return set("dimension", dimension);
  }

  /** Default {@link Metric#COSINE}. Named vectors have their own. */
  public CollectionBuilder metric(Metric metric) {
    return set("metric", metric);
  }

  /** Default {@link Index#HNSW}. Named vectors have their own. Server 1.7.0 or newer. */
  public CollectionBuilder index(Index index) {
    return set("index", index);
  }

  /** Default {@link Encoding#FLOAT32}. Named vectors have their own. Server 1.7.0 or newer. */
  public CollectionBuilder encoding(Encoding encoding) {
    return set("encoding", encoding);
  }

  /** Adds a named vector that documents can have (server 1.7.0 or newer). */
  public CollectionBuilder vector(String name, int dimension) {
    return vector(name, dimension, settings -> {});
  }

  /** Adds a named vector with settings: {@code vector("image", 512, v -> v.index(Index.IVF))}. */
  public CollectionBuilder vector(String name, int dimension, Consumer<VectorBuilder> settings) {
    VectorBuilder vector = new VectorBuilder(dimension);
    settings.accept(vector);
    vectors.put(name, vector.settings);
    return this;
  }

  /** Links per node of the search graph. Default 16. Fixed once the collection exists. */
  public CollectionBuilder hnswM(int links) {
    return set("hnsw_m", links);
  }

  /** Effort of building the search graph. Default 128. Fixed once the collection exists. */
  public CollectionBuilder hnswEfConstruction(int ef) {
    return set("hnsw_ef_construction", ef);
  }

  /**
   * Groups per segment of an {@link Index#IVF} index. Default: the square root of the number of
   * vectors. Fixed once the collection exists.
   */
  public CollectionBuilder ivfLists(int lists) {
    return set("ivf_lists", lists);
  }

  /** Creates the collection, or returns the existing one of that name unchanged. */
  public Collection create() {
    return AsterClient.await(createAsync());
  }

  /** Creates the collection, or returns the existing one of that name unchanged. */
  public CompletableFuture<Collection> createAsync() {
    Map<String, Object> request = new LinkedHashMap<>(settings);
    if (vectors.isEmpty()) {
      request.putIfAbsent("metric", Metric.COSINE);
    } else {
      request.put("vectors", vectors);
    }
    return collection.create(request);
  }
}
