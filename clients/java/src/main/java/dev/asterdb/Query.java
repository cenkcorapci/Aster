package dev.asterdb;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CompletableFuture;
import java.util.function.Consumer;

/**
 * A search under construction, from {@link Collection#query}, {@link Collection#like} or {@link
 * Collection#match}.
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
  private final List<String> selected = new ArrayList<>();
  private final List<Object> matches = new ArrayList<>();
  private Filter filter;
  private final List<String> sort = new ArrayList<>();
  private final Map<String, Object> aggregates = new LinkedHashMap<>();
  private final Map<String, Object> refinement = new LinkedHashMap<>();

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

  /**
   * With {@link #tags}: may use the {@link Index#HNSW} index where that is faster (server 1.10.0
   * or newer). That is when many documents carry the tags. Like a search without tags it may then
   * miss one; the default is exact.
   */
  public Query fastTags() {
    return set("fast_tags", true);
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

  /** How much the vector without a name counts beside a {@link #match}. Default 1. */
  public Query weight(double weight) {
    return set("weight", weight);
  }

  /**
   * Also searches for the words of a text, in a column with {@link ColumnBuilder#search} (server
   * 1.9.0 or newer): {@code query(vector).match("title", "desk lamp")}. The results are combined
   * like those of several vectors, see {@link #fusion}.
   */
  public Query match(String column, String text) {
    return match(column, text, options -> {});
  }

  /** Like {@link #match(String, String)} with options: {@code m -> m.weight(2).all()}. */
  public Query match(String column, String text, Consumer<MatchBuilder> options) {
    return match(new MatchBuilder(column, "text", text), options);
  }

  /** Also searches a sparse column (server 1.9.0 or newer). */
  public Query match(String column, SparseVector vector) {
    return match(column, vector, options -> {});
  }

  /** Like {@link #match(String, SparseVector)} with options: {@code m -> m.weight(2)}. */
  public Query match(String column, SparseVector vector, Consumer<MatchBuilder> options) {
    return match(new MatchBuilder(column, "sparse", vector), options);
  }

  private Query match(MatchBuilder match, Consumer<MatchBuilder> options) {
    options.accept(match);
    matches.add(match.request);
    return this;
  }

  /** The columns that hits have, or {@code "*"} for all (server 1.9.0 or newer). Default: none. */
  public Query select(String... columns) {
    selected.addAll(List.of(columns));
    return this;
  }

  /**
   * How many of the best the steps below choose from, up to 10,000 (server 1.9.0 or newer). Default:
   * the server looks further until there are enough.
   */
  public Query candidates(int count) {
    refinement.put("candidates", count);
    return this;
  }

  /**
   * Only documents with these values (server 1.9.0 or newer): {@code where(lt("price", 60))}, see
   * {@link Filter}. After a second call, both must be true.
   */
  public Query where(Filter filter) {
    this.filter = this.filter == null ? filter : this.filter.and(filter);
    return this;
  }

  /**
   * By columns instead of the score (server 1.9.0 or newer): {@code "price"}, or {@code "-price"}
   * for the highest first. {@code "score"} is possible too. Those given first count most.
   */
  public Query sort(String... keys) {
    sort.addAll(List.of(keys));
    return this;
  }

  /**
   * Only the best document with each value (server 1.9.0 or newer), for example to show every product
   * once. {@link #topK} and {@link #offset} count groups then. See {@link #runGroups}.
   */
  public Query groupBy(String column) {
    return groupBy(column, 1);
  }

  /** At most {@code size} documents with the same value (server 1.9.0 or newer). */
  public Query groupBy(String column, int size) {
    refinement.put("group_by", column);
    refinement.put("group_size", size);
    return this;
  }

  /**
   * Adds a number of each group, or of all without {@link #groupBy} (server 1.9.0 or newer): {@code
   * aggregate("cheapest", Aggregate.min("price"))}. {@link #runGroups} returns it.
   */
  public Query aggregate(String name, Aggregate aggregate) {
    aggregates.put(name, aggregate.json);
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
    return collection.search(request());
  }

  /**
   * The groups of {@link #groupBy}, with their hits. With only {@link #aggregate}, it is one group
   * with all hits.
   */
  public List<Group> runGroups() {
    return AsterClient.await(runGroupsAsync());
  }

  /** Like {@link #runGroups}. */
  public CompletableFuture<List<Group>> runGroupsAsync() {
    if (aggregates.isEmpty() && !refinement.containsKey("group_by")) {
      throw new IllegalStateException("groups need groupBy or aggregate");
    }
    return collection.searchGroups(request());
  }

  private Map<String, Object> request() {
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
    if (!selected.isEmpty()) {
      request.put("columns", selected);
    }
    if (!matches.isEmpty()) {
      request.put("match", matches);
    }
    Map<String, Object> refine = new LinkedHashMap<>(refinement);
    if (filter != null) {
      refine.put("where", filter.json());
    }
    if (!sort.isEmpty()) {
      refine.put("sort", sort);
    }
    if (!aggregates.isEmpty()) {
      refine.put("aggregate", aggregates);
    }
    if (!refine.isEmpty()) {
      request.put("refine", refine);
    }
    return request;
  }
}
