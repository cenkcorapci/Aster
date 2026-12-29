package dev.asterdb;

import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.CompletableFuture;
import java.util.function.Consumer;

/**
 * Creates a collection; from {@link AsterClient#newCollection}. It needs a {@link #dimension},
 * named vectors, or columns:
 *
 * <pre>{@code
 * aster.newCollection("shop")
 *     .vector("text", 384)
 *     .vector("image", 512, v -> v.metric(Metric.L2).index(Index.IVF))
 *     .column("title", ColumnType.STRING, c -> c.search().stemmer(Stemmer.ENGLISH))
 *     .column("price", ColumnType.FLOAT)
 *     .create();
 * }</pre>
 */
public final class CollectionBuilder extends SettingsBuilder<CollectionBuilder> {
  private final Collection collection;
  private final Map<String, Object> vectors = new LinkedHashMap<>();
  private final Map<String, Object> columns = new LinkedHashMap<>();

  CollectionBuilder(Collection collection) {
    this.collection = collection;
  }

  /** The length of every vector. Required, unless there are named ones, or columns. */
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

  /** Adds a column that documents can have a value in (server 1.9.0 or newer). */
  public CollectionBuilder column(String name, ColumnType type) {
    return column(name, type, settings -> {});
  }

  /**
   * Adds a column with full-text search: {@code column("title", ColumnType.STRING, c ->
   * c.search().stemmer(Stemmer.ENGLISH))}. Columns are fixed once the collection exists.
   */
  public CollectionBuilder column(String name, ColumnType type, Consumer<ColumnBuilder> settings) {
    ColumnBuilder column = new ColumnBuilder(type);
    settings.accept(column);
    columns.put(name, column.settings());
    return this;
  }

  /**
   * How many nodes of a cluster have a copy (server 1.8.0 or newer). Default that of the server,
   * normally 3. Fixed once the collection exists.
   */
  public CollectionBuilder replicationFactor(int copies) {
    return set("replication_factor", copies);
  }

  /**
   * How many copies in a cluster a write waits for. Default {@link Consistency#QUORUM}. Fixed once
   * the collection exists; {@link Collection#withConsistency} is for some requests.
   */
  public CollectionBuilder writeConsistency(Consistency level) {
    return set("write_consistency", level);
  }

  /**
   * How many copies a read or a search asks. Default {@link Consistency#QUORUM}. Fixed once the
   * collection exists; {@link Collection#withConsistency} is for some requests.
   */
  public CollectionBuilder readConsistency(Consistency level) {
    return set("read_consistency", level);
  }

  /**
   * Splits the collection into this many parts, 1 to 64, that each find their own nodes in a
   * cluster (server 1.9.0 or newer). Default 1. Fixed once the collection exists.
   */
  public CollectionBuilder virtualNodes(int parts) {
    return set("virtual_nodes", parts);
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
    if (!columns.isEmpty()) {
      request.put("columns", columns);
    }
    if (vectors.isEmpty()) {
      if (columns.isEmpty() || settings.containsKey("dimension")) {
        request.putIfAbsent("metric", Metric.COSINE);
      }
    } else {
      request.put("vectors", vectors);
    }
    return collection.create(request);
  }
}
