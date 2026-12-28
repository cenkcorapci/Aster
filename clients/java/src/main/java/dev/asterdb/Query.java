package dev.asterdb;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CompletableFuture;

/**
 * A search under construction, from {@link Collection#query}.
 *
 * <pre>{@code
 * List<Hit> hits = products.query(vector).topK(5).tag("sale").run();
 * }</pre>
 */
public final class Query {
  private final Collection collection;
  private final float[] vector;
  private final List<String> tags = new ArrayList<>();
  private int topK = 10;
  private int efSearch;

  Query(Collection collection, float[] vector) {
    this.collection = collection;
    this.vector = vector;
  }

  /** How many documents to return. Default 10. */
  public Query topK(int count) {
    this.topK = count;
    return this;
  }

  /** Higher finds more of the true neighbours and takes longer. */
  public Query efSearch(int ef) {
    this.efSearch = ef;
    return this;
  }

  /** Only documents with this tag, and all others given. */
  public Query tag(String tag) {
    tags.add(tag);
    return this;
  }

  /** Only documents with all of these tags. */
  public Query tags(List<String> tags) {
    this.tags.addAll(tags);
    return this;
  }

  /** The nearest documents, best first. */
  public List<Hit> run() {
    return AsterClient.await(runAsync());
  }

  /** The nearest documents, best first. */
  public CompletableFuture<List<Hit>> runAsync() {
    return collection.search(vector, topK, efSearch, tags);
  }
}
