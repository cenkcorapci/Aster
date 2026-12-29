package dev.asterdb;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CompletableFuture;

/**
 * A search under construction, from {@link Collection#query} or {@link Collection#like}.
 *
 * <pre>{@code
 * List<Hit> hits = products.query(vector).topK(5).tag("sale").run();
 * }</pre>
 */
public final class Query {
  private final Collection collection;
  private final Map<String, Object> options = new LinkedHashMap<>();
  private final Map<String, float[]> vectors = new LinkedHashMap<>();
  private final Map<String, Double> weights = new LinkedHashMap<>();
  private final List<String> fields = new ArrayList<>();
  private final List<String> tags = new ArrayList<>();

  Query(Collection collection) {
    this.collection = collection;
    topK(10);
  }

  Query set(String name, Object value) {
    options.put(name, value);
    return this;
  }

  /**
   * Also searches near this named vector: {@code query("title", title).vector("image", image)}
   * finds what is near in both.
   */
  public Query vector(String name, float... vector) {
    vectors.put(name, vector);
    return this;
  }

  Query vectors(Map<String, float[]> vectors) {
    this.vectors.putAll(vectors);
    return this;
  }

  /** How many documents to return. Default 10. */
  public Query topK(int count) {
    return set("top_k", count);
  }

  /** Leaves out this many of the best, to get the next page (server 1.7.0 or newer). */
  public Query offset(int count) {
    return set("offset", count);
  }

  /** Only documents that score at least this much (server 1.7.0 or newer). */
  public Query minScore(double score) {
    return set("min_score", score);
  }

  /** Higher finds more of the true neighbours and takes longer. */
  public Query efSearch(int ef) {
    if (ef > 0) {
      return set("ef_search", ef);
    }
    options.remove("ef_search");
    return this;
  }

  /** Same as {@link #efSearch} for an {@link Index#IVF} index: how many lists to read. */
  public Query probes(int lists) {
    return set("probes", lists);
  }

  /** How much a named vector counts when several are searched. Default 1. */
  public Query weight(String name, double weight) {
    weights.put(name, weight);
    return this;
  }

  /** How the scores of several named vectors become one. Default {@link Fusion#RANK}. */
  public Query fusion(Fusion fusion) {
    return set("fusion", fusion);
  }

  /** With {@link Collection#like}: the named vectors to compare. Default: all. */
  public Query fields(String... names) {
    fields.addAll(List.of(names));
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
    Map<String, Object> request = new LinkedHashMap<>(options);
    if (!vectors.isEmpty()) {
      request.put("vectors", vectors);
    }
    if (!weights.isEmpty()) {
      request.put("weights", weights);
    }
    if (!fields.isEmpty()) {
      request.put("fields", fields);
    }
    if (!tags.isEmpty()) {
      request.put("tags", tags);
    }
    return collection.search(request);
  }
}
