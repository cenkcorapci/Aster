package dev.asterdb;

import java.net.URI;
import java.net.URLEncoder;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.concurrent.ExecutionException;
import java.util.function.Supplier;

/**
 * Client for the Aster vector database. Talks to {@code aster serve} over its HTTP JSON API and
 * needs nothing but the JDK. Thread-safe; connections are reused.
 *
 * <pre>{@code
 * AsterClient aster = AsterClient.builder().url("http://127.0.0.1:8080").build();
 * Collection products = aster.newCollection("products").dimension(3).create();
 *
 * products.upsert(Document.builder("sku-1").vector(0.1f, 0.2f, 0.3f).tag("sale").build());
 * List<Hit> hits = products.query(0.1f, 0.2f, 0.3f).topK(5).tag("sale").run();
 * }</pre>
 *
 * <p>Every operation has an {@code Async} twin that returns a {@link CompletableFuture}. Failures
 * are {@link AsterException}s; as usual, a future may wrap them in a {@link CompletionException}.
 */
public final class AsterClient {
  private final HttpClient http;
  private final List<String> bases;
  private final String apiKey;
  private final Duration timeout;
  private final String name;

  private AsterClient(Builder builder) {
    this.http =
        HttpClient.newBuilder()
            .version(HttpClient.Version.HTTP_1_1)
            .connectTimeout(builder.timeout)
            .build();
    List<String> bases = new ArrayList<>();
    for (String url : builder.urls) {
      bases.add(url.replaceAll("/+$", ""));
    }
    if (bases.isEmpty()) {
      throw new IllegalArgumentException("the client needs a URL");
    }
    this.bases = List.copyOf(bases);
    this.apiKey = builder.apiKey;
    this.timeout = builder.timeout;
    this.name = builder.name;
  }

  /** Starts a client. */
  public static Builder builder() {
    return new Builder();
  }

  /** Builds an {@link AsterClient}. */
  public static final class Builder {
    private List<String> urls = List.of("http://127.0.0.1:8080");
    private String apiKey;
    private Duration timeout = Duration.ofSeconds(30);
    private String name;

    private Builder() {}

    /** The server's address. Default {@code http://127.0.0.1:8080}. */
    public Builder url(String url) {
      this.urls = List.of(url);
      return this;
    }

    /**
     * Several addresses of a cluster. The first is used, and the rest are tried in order if a
     * connection fails.
     */
    public Builder urls(String... urls) {
      if (urls.length == 0) {
        throw new IllegalArgumentException("the client needs a URL");
      }
      this.urls = List.of(urls);
      return this;
    }

    /** Sent with every request. */
    public Builder apiKey(String key) {
      this.apiKey = key;
      return this;
    }

    /** Per request. Default 30 seconds. */
    public Builder timeout(Duration timeout) {
      this.timeout = timeout;
      return this;
    }

    /**
     * Who is asking, such as the name of your service, to recognise its searches: see {@link
     * AsterClient#queries(String)}.
     *
     * @throws IllegalArgumentException if it has other characters than those of ASCII
     */
    public Builder name(String name) {
      if (name != null && !name.chars().allMatch(c -> c >= ' ' && c <= '~')) {
        throw new IllegalArgumentException("the name of a client must be printable ASCII: " + name);
      }
      this.name = name;
      return this;
    }

    /** Performs no I/O. */
    public AsterClient build() {
      return new AsterClient(this);
    }
  }

  /** Returns normally when the server answers. */
  public void health() {
    await(healthAsync());
  }

  /** Completes normally when the server answers. */
  public CompletableFuture<Void> healthAsync() {
    return send("GET", "/health", () -> "").thenApply(answer -> null);
  }

  /** Describes every collection. */
  public List<CollectionInfo> listCollections() {
    return await(listCollectionsAsync());
  }

  /** Describes every collection. */
  public CompletableFuture<List<CollectionInfo>> listCollectionsAsync() {
    return send("GET", "/v1/collections", () -> "")
        .thenApply(
            answer ->
                ((List<?>) answer.get("collections"))
                    .stream().map(item -> CollectionInfo.of((Map<?, ?>) item)).toList());
  }

  /** Totals of the server. */
  public Usage usage() {
    return await(usageAsync());
  }

  /** Totals of the server. */
  public CompletableFuture<Usage> usageAsync() {
    return send("GET", "/v1/usage", () -> "").thenApply(Usage::of);
  }

  /** The nodes of the cluster and their state (server 1.8.0 or newer). */
  public Cluster cluster() {
    return await(clusterAsync());
  }

  /** The nodes of the cluster and their state (server 1.8.0 or newer). */
  public CompletableFuture<Cluster> clusterAsync() {
    return send("GET", "/v1/cluster", () -> "").thenApply(Cluster::of);
  }

  /** Starts removing a node. */
  public void removeNode(String id) {
    removeNode(id, false);
  }

  /** Starts removing a node. Force skips draining the node first. */
  public void removeNode(String id, boolean force) {
    await(removeNodeAsync(id, force));
  }

  /** Completes once the server accepts the removal request. */
  public CompletableFuture<Void> removeNodeAsync(String id, boolean force) {
    String path = "/v1/cluster/nodes/" + escape(id) + (force ? "?force=true" : "");
    return send("DELETE", path, () -> "").thenApply(answer -> null);
  }

  /** The searches that are running, the longest first (server 1.9.0 or newer). */
  public List<RunningQuery> queries() {
    return await(queriesAsync());
  }

  /** The searches that are running, the longest first (server 1.9.0 or newer). */
  public CompletableFuture<List<RunningQuery>> queriesAsync() {
    return queriesAt("/v1/queries");
  }

  /** The running searches of the clients with this {@link Builder#name}. */
  public List<RunningQuery> queries(String client) {
    return await(queriesAsync(client));
  }

  /** The running searches of the clients with this {@link Builder#name}. */
  public CompletableFuture<List<RunningQuery>> queriesAsync(String client) {
    return queriesAt("/v1/queries?client=" + escape(client));
  }

  private CompletableFuture<List<RunningQuery>> queriesAt(String path) {
    return send("GET", path, () -> "")
        .thenApply(
            answer ->
                ((List<?>) answer.get("queries"))
                    .stream().map(item -> RunningQuery.of((Map<?, ?>) item)).toList());
  }

  /**
   * Stops one of the {@link #queries()}. Whoever waits for it gets an {@link AsterException} with
   * status 499. Fails with status 404 if it is not running any more.
   */
  public void stopQuery(String id) {
    await(stopQueryAsync(id));
  }

  /** Like {@link #stopQuery}. */
  public CompletableFuture<Void> stopQueryAsync(String id) {
    return send("DELETE", "/v1/queries/" + escape(id), () -> "").thenApply(answer -> null);
  }

  /** Stops all searches of the clients with this {@link Builder#name}. Returns how many. */
  public long stopQueries(String client) {
    return await(stopQueriesAsync(client));
  }

  /** Stops all searches of the clients with this {@link Builder#name}. Completes with how many. */
  public CompletableFuture<Long> stopQueriesAsync(String client) {
    return send("DELETE", "/v1/queries?client=" + escape(client), () -> "")
        .thenApply(answer -> Json.number(answer, "stopped"));
  }

  /** Flushes every collection, for example before a shutdown. Returns how many. */
  public long flushAll() {
    return await(flushAllAsync());
  }

  /** Flushes every collection, for example before a shutdown. Completes with how many. */
  public CompletableFuture<Long> flushAllAsync() {
    return send("POST", "/v1/admin/drain", () -> "")
        .thenApply(answer -> Json.number(answer, "collections_flushed"));
  }

  /** Raw Prometheus text from {@code /metrics}. */
  public String metrics() {
    return await(metricsAsync());
  }

  /** Raw Prometheus text from {@code /metrics}. */
  public CompletableFuture<String> metricsAsync() {
    return exchange("GET", "/metrics", () -> "");
  }

  /** Starts a new collection: {@code newCollection("products").dimension(384).create()}. */
  public CollectionBuilder newCollection(String name) {
    return new CollectionBuilder(collection(name));
  }

  /** A handle to an existing collection; performs no I/O. */
  public Collection collection(String name) {
    return new Collection(this, name);
  }

  static String escape(String segment) {
    return URLEncoder.encode(segment, StandardCharsets.UTF_8).replace("+", "%20");
  }

  /** Completes with the parsed answer or fails with an AsterException. */
  CompletableFuture<Map<?, ?>> send(String method, String path, Supplier<String> body) {
    return exchange(method, path, body)
        .thenApply(
            text -> {
              Object json = parse(text);
              if (json instanceof Map<?, ?> map) {
                return map;
              }
              throw new AsterException(0, text, null);
            });
  }

  /** The body of a successful answer. Tries the next address if a connection fails. */
  private CompletableFuture<String> exchange(
      String method, String path, Supplier<String> body) {
    return exchange(method, path, body, 0);
  }

  private CompletableFuture<String> exchange(
      String method, String path, Supplier<String> body, int index) {
    CompletableFuture<HttpResponse<String>> response;
    try {
      HttpRequest.Builder request =
          HttpRequest.newBuilder(URI.create(bases.get(index) + path))
              .timeout(timeout)
              .header("Content-Type", "application/json")
              .method(method, HttpRequest.BodyPublishers.ofString(body.get()));
      if (apiKey != null) {
        request.header("X-API-Key", apiKey);
      }
      if (name != null) {
        request.header("X-Aster-Client", name);
      }
      response = http.sendAsync(request.build(), HttpResponse.BodyHandlers.ofString());
    } catch (IllegalArgumentException e) { // a bad URL or vector
      return CompletableFuture.failedFuture(new AsterException(0, e.getMessage(), e));
    }
    return response.handle(
            (answer, error) -> {
              if (error != null) {
                AsterException failure = unwrap(error);
                if (failure.status() == 0 && index + 1 < bases.size()) {
                  return null; // try the next address
                }
                throw failure;
              }
              if (answer.statusCode() < 300) {
                return answer.body();
              }
              Object json = parse(answer.body());
              // Not from Aster, e.g. a proxy's error page, if there is no "error".
              String message =
                  json instanceof Map<?, ?> map && map.get("error") instanceof String s
                      ? s
                      : answer.body();
              throw new AsterException(answer.statusCode(), message, null);
            })
        .thenCompose(
            text ->
                text == null
                    ? exchange(method, path, body, index + 1)
                    : CompletableFuture.completedFuture(text));
  }

  private static Object parse(String body) {
    try {
      return Json.parse(body);
    } catch (IllegalArgumentException e) {
      return null;
    }
  }

  static AsterException unwrap(Throwable error) {
    Throwable cause = error;
    while ((cause instanceof CompletionException || cause instanceof ExecutionException)
        && cause.getCause() != null) {
      cause = cause.getCause();
    }
    return cause instanceof AsterException e
        ? e
        : new AsterException(0, "request failed: " + cause, cause);
  }

  static <T> T await(CompletableFuture<T> future) {
    try {
      return future.get();
    } catch (ExecutionException e) {
      AsterException cause = unwrap(e);
      // A new one, so that the stack trace shows the caller.
      throw new AsterException(cause.status(), cause.getMessage(), cause);
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      throw new AsterException(0, "interrupted", e);
    }
  }
}
