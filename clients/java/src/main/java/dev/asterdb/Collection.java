package dev.asterdb;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.concurrent.CompletableFuture;

/** Handle to one collection. Immutable and thread-safe. */
public final class Collection {
  private final AsterClient client;
  private final String path;

  Collection(AsterClient client, String name) {
    this.client = client;
    this.path = "/v1/collections/" + AsterClient.escape(name);
  }

  private String doc(String id) {
    return path + "/docs/" + AsterClient.escape(id);
  }

  CompletableFuture<Collection> create(
      int dimension, Metric metric, Map<String, Long> settings) {
    return client
        .send(
            "PUT",
            path,
            () -> {
              StringBuilder body = new StringBuilder("{\"dimension\":").append(dimension);
              body.append(",\"metric\":\"");
              body.append(metric.wireName()).append('"');
              settings.forEach((name, value) -> append(body.append(','), name, value));
              return body.append('}').toString();
            })
        .thenApply(answer -> this);
  }

  private static void append(StringBuilder body, String name, long value) {
    body.append('"').append(name).append("\":").append(value);
  }

  CompletableFuture<CollectionInfo> change(Map<String, Long> settings) {
    return client
        .send(
            "PATCH",
            path,
            () -> {
              StringBuilder body = new StringBuilder("{");
              settings.forEach(
                  (name, value) -> append(body.append(body.length() > 1 ? "," : ""), name, value));
              return body.append('}').toString();
            })
        .thenApply(CollectionInfo::of);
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
        .send(
            "PUT",
            doc(document.id()),
            () -> {
              StringBuilder body = new StringBuilder();
              Json.write(body, document);
              return body.toString();
            })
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
            path + "/docs",
            () -> {
              StringBuilder body = new StringBuilder("{\"docs\":[");
              String separator = "";
              for (Document document : documents) {
                body.append(separator);
                Json.write(body, document);
                separator = ",";
              }
              return body.append("]}").toString();
            })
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

  private static Document document(Map<?, ?> json) {
    List<?> values = (List<?>) json.get("vector");
    float[] vector = new float[values.size()];
    for (int i = 0; i < vector.length; i++) {
      vector[i] = Float.parseFloat(values.get(i).toString());
    }
    List<String> tags = new ArrayList<>();
    if (json.get("tags") instanceof List<?> list) {
      list.forEach(tag -> tags.add((String) tag));
    }
    String metadata = json.get("metadata") instanceof String s ? s : "";
    Long timestamp =
        json.get("timestamp") == null ? null : Long.valueOf(json.get("timestamp").toString());
    return new Document((String) json.get("id"), vector, tags, metadata, timestamp);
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
    return new Query(this, vector);
  }

  CompletableFuture<List<Hit>> search(float[] vector, int topK, int efSearch, List<String> tags) {
    return client
        .send(
            "POST",
            path + "/search",
            () -> {
              StringBuilder body = new StringBuilder("{\"vector\":");
              Json.write(body, vector);
              body.append(",\"top_k\":").append(topK);
              if (efSearch > 0) {
                body.append(",\"ef_search\":").append(efSearch);
              }
              if (!tags.isEmpty()) {
                body.append(",\"tags\":");
                Json.write(body, tags);
              }
              return body.append('}').toString();
            })
        .thenApply(
            answer -> {
              List<Hit> hits = new ArrayList<>();
              for (Object item : (List<?>) answer.get("hits")) {
                Map<?, ?> hit = (Map<?, ?>) item;
                double score = Double.parseDouble(hit.get("score").toString());
                hits.add(new Hit((String) hit.get("id"), score));
              }
              return List.copyOf(hits);
            });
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
