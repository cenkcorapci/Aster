package dev.asterdb;

import java.util.concurrent.CompletableFuture;

/** Creates a collection; from {@link AsterClient#newCollection}. */
public final class CollectionBuilder {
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

  /** Creates the collection, or returns the existing one of that name. */
  public Collection create() {
    return AsterClient.await(createAsync());
  }

  /** Creates the collection, or returns the existing one of that name. */
  public CompletableFuture<Collection> createAsync() {
    return collection.create(dimension, metric);
  }
}
