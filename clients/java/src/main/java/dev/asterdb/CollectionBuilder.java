package dev.asterdb;

import java.util.concurrent.CompletableFuture;

/** Creates a collection; from {@link AsterClient#newCollection}. */
public final class CollectionBuilder extends SettingsBuilder<CollectionBuilder> {
  private final Collection collection;
  private int dimension;
  private Metric metric = Metric.COSINE;

  CollectionBuilder(Collection collection) {
    this.collection = collection;
  }

  /** The length of every vector. Required. */
  public CollectionBuilder dimension(int dimension) {
    this.dimension = dimension;
    return this;
  }

  /** Default {@link Metric#COSINE}. */
  public CollectionBuilder metric(Metric metric) {
    this.metric = metric;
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

  /** Creates the collection, or returns the existing one of that name unchanged. */
  public Collection create() {
    return AsterClient.await(createAsync());
  }

  /** Creates the collection, or returns the existing one of that name unchanged. */
  public CompletableFuture<Collection> createAsync() {
    return collection.create(dimension, metric, settings);
  }
}
