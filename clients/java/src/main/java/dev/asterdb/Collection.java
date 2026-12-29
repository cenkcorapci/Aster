package dev.asterdb;

import java.time.Instant;
import java.time.temporal.ChronoUnit;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Optional;
import java.util.concurrent.CompletableFuture;
import java.util.function.Consumer;

/** Handle to one collection. Immutable and thread-safe. */
public final class Collection {
  private final AsterClient client;
  private final String path;
  private final String query; // of requests about documents

  Collection(AsterClient client, String name) {
    this(client, "/v1/collections/" + AsterClient.escape(name), "");
  }

  private Collection(AsterClient client, String path, String query) {
    this.client = client;
    this.path = path;
    this.query = query;
  }

  /**
   * The same collection, whose reads, writes and searches wait for this many replicas, whatever it
   * is set to (server 1.8.0 or newer): {@code
   * products.withConsistency(Consistency.ALL).get("sku-1")}.
   */
  public Collection withConsistency(Consistency level) {
    String name = level.name().toLowerCase(Locale.ROOT);
    return new Collection(client, path, "?consistency=" + name);
  }

  private String doc(String id) {
    return path + "/docs/" + AsterClient.escape(id) + query;
  }

  CompletableFuture<Collection> create(Map<String, Object> request) {
    return client.send("PUT", path, () -> json(request)).thenApply(answer -> this);
  }

  CompletableFuture<CollectionInfo> change(Map<String, Object> settings) {
    return client.send("PATCH", path, () -> json(settings)).thenApply(CollectionInfo::of);
  }

  private static String json(Object value) {
    StringBuilder out = new StringBuilder();
    Json.write(out, value);
    return out.toString();
  }

  /** The configuration. */
  public CollectionInfo info() {
    return AsterClient.await(infoAsync());
  }

  /** The configuration. */
  public CompletableFuture<CollectionInfo> infoAsync() {
    return client.send("GET", path, () -> "").thenApply(CollectionInfo::of);
  }

  /**
   * Starts a change of the running collection's settings (server 1.6.0 or newer): {@code
   * configure().maxVectors(2_000_000).hnswEfSearch(128).apply()}. Settings not given stay as they
   * are.
   */
  public Configuration configure() {
    return new Configuration(this);
  }

  /** Live numbers. */
  public CollectionStats stats() {
    return AsterClient.await(statsAsync());
  }

  /** Live numbers. */
  public CompletableFuture<CollectionStats> statsAsync() {
    return client.send("GET", path + "/stats", () -> "").thenApply(CollectionStats::of);
  }

  /**
   * Merges all segments and reclaims the space of deleted documents. Flush first to include recent
   * ones. Raise the client's timeout for large collections; after a timeout the server still
   * finishes the work.
   */
  public void compact() {
    AsterClient.await(compactAsync());
  }

  /** Like {@link #compact}. */
  public CompletableFuture<Void> compactAsync() {
    return client.send("POST", path + "/compact", () -> "").thenApply(answer -> null);
  }

  /** Inserts or replaces one document. */
  public void upsert(Document document) {
    AsterClient.await(upsertAsync(document));
  }

  /** Inserts or replaces one document. */
  public CompletableFuture<Void> upsertAsync(Document document) {
    return client
        .send("PUT", doc(document.id()), () -> json(request(document)))
        .thenApply(answer -> null);
  }

  /**
   * Writes many documents in one request (server 1.2.0 or newer). Limited to 16 MiB and 10,000
   * documents with distinct ids.
   */
  public void upsertBatch(List<Document> documents) {
    AsterClient.await(upsertBatchAsync(documents));
  }

  /** Like {@link #upsertBatch}. */
  public CompletableFuture<Void> upsertBatchAsync(List<Document> documents) {
    return client
        .send(
            "POST",
            path + "/docs" + query,
            () -> json(Map.of("docs", documents.stream().map(Collection::request).toList())))
        .thenApply(answer -> null);
  }

  /** The document, or empty if there is none. */
  public Optional<Document> get(String id) {
    return AsterClient.await(getAsync(id));
  }

  /** The document, or empty if there is none. */
  public CompletableFuture<Optional<Document>> getAsync(String id) {
    return client
        .send("GET", doc(id), () -> "")
        .handle(
            (answer, error) -> {
              if (error == null) {
                return Optional.of(document(answer));
              }
              AsterException e = AsterClient.unwrap(error);
              if (e.status() == 404) {
                return Optional.<Document>empty();
              }
              throw e;
            });
  }

  private static Map<String, Object> request(Document document) {
    Map<String, Object> request = new LinkedHashMap<>();
    request.put("id", document.id());
    if (document.vector().length > 0
        || (document.vectors().isEmpty() && document.columns().isEmpty())) {
      request.put("vector", document.vector());
    }
    if (!document.vectors().isEmpty()) {
      request.put("vectors", document.vectors());
    }
    request.put("tags", document.tags());
    if (!document.columns().isEmpty()) {
      request.put("columns", document.columns().asMap());
    }
    if (document.ttl() != null) {
      request.put("ttl_seconds", Json.seconds(document.ttl()));
    }
    if (document.timestamp() != null) {
      request.put("timestamp", document.timestamp());
    }
    request.put("metadata", document.metadata());
    return request;
  }

  private static Document document(Map<?, ?> json) {
    Map<String, float[]> vectors = new LinkedHashMap<>();
    if (json.get("vectors") instanceof Map<?, ?> named) {
      named.forEach((name, values) -> vectors.put((String) name, vector(values)));
    }
    List<String> tags = new ArrayList<>();
    if (json.get("tags") instanceof List<?> list) {
      list.forEach(tag -> tags.add((String) tag));
    }
    String metadata = json.get("metadata") instanceof String s ? s : "";
    Long timestamp =
        json.get("timestamp") == null ? null : Long.valueOf(json.get("timestamp").toString());
    Instant expiresAt =
        json.get("expires_at") == null
            ? null
            : Instant.EPOCH.plus(Json.number(json, "expires_at"), ChronoUnit.MICROS);
    return new Document(
        (String) json.get("id"),
        vector(json.get("vector")),
        tags,
        metadata,
        timestamp,
        vectors,
        Values.read(json.get("columns")),
        null,
        expiresAt);
  }

  /** The numbers of a JSON array; none if it is missing. */
  private static float[] vector(Object json) {
    List<?> values = json instanceof List<?> list ? list : List.of();
    float[] vector = new float[values.size()];
    for (int i = 0; i < vector.length; i++) {
      vector[i] = Float.parseFloat(values.get(i).toString());
    }
    return vector;
  }

  /** Removes a document. */
  public void delete(String id) {
    AsterClient.await(deleteAsync(id));
  }

  /** Removes a document. */
  public CompletableFuture<Void> deleteAsync(String id) {
    return client.send("DELETE", doc(id), () -> "").thenApply(answer -> null);
  }

  /** Starts a search: {@code query(vector).topK(5).run()}. */
  public Query query(float... vector) {
    return new Query(this).set("vector", vector);
  }

  /**
   * Starts a search in a collection with named vectors (server 1.7.0 or newer): {@code
   * query("title", title).run()}. {@link Query#vector} adds more of them.
   */
  public Query query(String name, float... vector) {
    return new Query(this).vector(name, vector);
  }

  /** Starts a search near all of these named vectors (server 1.7.0 or newer). */
  public Query query(Map<String, float[]> vectors) {
    return new Query(this).vectors(vectors);
  }

  /**
   * Starts a search near a stored document, which is not among the hits (server 1.7.0 or newer):
   * {@code like("sku-1").topK(5).run()}. Fails with status 404 if there is no such document.
   */
  public Query like(String id) {
    return new Query(this).set("like", id);
  }

  /**
   * Starts a search for the words of a text, in a column with {@link ColumnBuilder#search} (server
   * 1.9.0 or newer): {@code match("title", "desk lamp").run()}. {@link Query#match} adds one to a
   * search near a vector.
   */
  public Query match(String column, String text) {
    return new Query(this).match(column, text);
  }

  /** Like {@link #match(String, String)} with options: {@code match("title", "desk lamp", m -> m.all())}. */
  public Query match(String column, String text, Consumer<MatchBuilder> options) {
    return new Query(this).match(column, text, options);
  }

  /** Starts a search in a sparse column (server 1.9.0 or newer). */
  public Query match(String column, SparseVector vector) {
    return new Query(this).match(column, vector);
  }

  CompletableFuture<List<Hit>> search(Map<String, Object> request) {
    return client
        .send("POST", path + "/search" + query, () -> json(request))
        .thenApply(Collection::hits);
  }

  CompletableFuture<List<Group>> searchGroups(Map<String, Object> request) {
    return client
        .send("POST", path + "/search" + query, () -> json(request))
        .thenApply(
            answer -> {
              // One group after the other.
              List<Hit> hits = hits(answer);
              List<Group> groups = new ArrayList<>();
              int at = 0;
              for (Object item : (List<?>) answer.get("groups")) {
                Map<?, ?> group = (Map<?, ?>) item;
                int end = at + (int) Json.number(group, "hits");
                groups.add(
                    new Group(
                        Values.plain(group.get("value")),
                        hits.subList(at, end),
                        Json.number(group, "count"),
                        Values.read(group.get("aggregates"))));
                at = end;
              }
              return Collections.unmodifiableList(groups);
            });
  }

  private static List<Hit> hits(Map<?, ?> answer) {
    return ((List<?>) answer.get("hits"))
        .stream().map(item -> hit((Map<?, ?>) item)).toList();
  }

  private static Hit hit(Map<?, ?> json) {
    Map<String, Double> scores = new LinkedHashMap<>();
    if (json.get("scores") instanceof Map<?, ?> named) {
      named.forEach((name, score) -> scores.put((String) name, number(score)));
    }
    return new Hit((String) json.get("id"), number(json.get("score")), scores, Values.read(json.get("columns")));
  }

  private static double number(Object json) {
    return Double.parseDouble(json.toString());
  }

  /** Seals recent writes and waits for their index. */
  public void flush() {
    AsterClient.await(flushAsync());
  }

  /** Seals recent writes and completes when their index is ready. */
  public CompletableFuture<Void> flushAsync() {
    return client.send("POST", path + "/flush", () -> "").thenApply(answer -> null);
  }

  /** Deletes the collection and its data. */
  public void drop() {
    AsterClient.await(dropAsync());
  }

  /** Deletes the collection and its data. */
  public CompletableFuture<Void> dropAsync() {
    return client.send("DELETE", path, () -> "").thenApply(answer -> null);
  }
}
