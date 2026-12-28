package io.github.cenkcorapci.aster;

import com.google.gson.Gson;
import com.google.gson.JsonObject;
import com.google.gson.JsonParseException;
import com.google.gson.JsonParser;
import java.io.IOException;
import java.net.URI;
import java.net.URLEncoder;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;

/**
 * Client for the Aster vector database. Talks to {@code aster serve} over its HTTP JSON API.
 * Thread-safe; connections are reused.
 *
 * <pre>{@code
 * AsterClient client = new AsterClient("http://127.0.0.1:8080");
 * AsterClient.Collection products = client.createCollection("products", 384, "cosine");
 * products.upsert(new Document("doc-1", vector, List.of("electronics"), "free text"));
 * List<Hit> hits = products.search(query, SearchOptions.topK(10));
 * }</pre>
 *
 * <p>Failed requests throw {@link AsterException}.
 */
public final class AsterClient {
  private static final Gson GSON = new Gson();

  private final HttpClient http =
      HttpClient.newBuilder()
          .version(HttpClient.Version.HTTP_1_1)
          .connectTimeout(Duration.ofSeconds(10))
          .build();
  private final String base;
  private final String apiKey;
  private final Duration timeout;

  /** A client without an API key and with a 30-second timeout. Performs no I/O. */
  public AsterClient(String url) {
    this(url, null, Duration.ofSeconds(30));
  }

  /**
   * Performs no I/O.
   *
   * @param url server address, such as {@code http://127.0.0.1:8080}
   * @param apiKey sent with every request, or null
   * @param timeout per request
   */
  public AsterClient(String url, String apiKey, Duration timeout) {
    this.base = url.replaceAll("/+$", "");
    this.apiKey = apiKey;
    this.timeout = timeout;
  }

  /** Returns normally when the server answers. */
  public void health() {
    send("GET", "/health", null);
  }

  /**
   * Creates a collection, or returns the existing one of that name.
   *
   * @param metric {@code cosine}, {@code l2} or {@code dot}
   */
  public Collection createCollection(String name, int dimension, String metric) {
    Collection collection = collection(name);
    send("PUT", collection.path, Map.of("dimension", dimension, "metric", metric));
    return collection;
  }

  /** A handle; performs no I/O. */
  public Collection collection(String name) {
    return new Collection("/v1/collections/" + escape(name));
  }

  private static String escape(String segment) {
    return URLEncoder.encode(segment, StandardCharsets.UTF_8).replace("+", "%20");
  }

  private String send(String method, String path, Object body) {
    HttpRequest.Builder request =
        HttpRequest.newBuilder(URI.create(base + path))
            .timeout(timeout)
            .header("Content-Type", "application/json")
            .method(
                method,
                HttpRequest.BodyPublishers.ofString(body == null ? "" : GSON.toJson(body)));
    if (apiKey != null) {
      request.header("X-API-Key", apiKey);
    }
    HttpResponse<String> response;
    try {
      response = http.send(request.build(), HttpResponse.BodyHandlers.ofString());
    } catch (IOException e) {
      throw new AsterException(0, "request failed: " + e, e);
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      throw new AsterException(0, "interrupted", e);
    }
    if (response.statusCode() >= 300) {
      throw new AsterException(response.statusCode(), errorMessage(response.body()), null);
    }
    return response.body();
  }

  private static String errorMessage(String body) {
    try {
      JsonObject object = JsonParser.parseString(body).getAsJsonObject();
      return object.get("error").getAsString();
    } catch (JsonParseException | IllegalStateException | NullPointerException e) {
      return body; // not from Aster, e.g. a proxy's error page
    }
  }

  private static final class SearchAnswer {
    List<Hit> hits;
  }

  /** Handle to one collection. */
  public final class Collection {
    private final String path;

    private Collection(String path) {
      this.path = path;
    }

    private String doc(String id) {
      return path + "/docs/" + escape(id);
    }

    /** Inserts or replaces one document. */
    public void upsert(Document document) {
      send("PUT", doc(document.id()), document);
    }

    /**
     * Writes many documents in one request (server 1.2.0 or newer). Limited to 16 MiB and 10,000
     * documents with distinct ids.
     */
    public void upsertBatch(List<Document> documents) {
      send("POST", path + "/docs", Map.of("docs", documents));
    }

    /** Returns the document, or empty if there is none. */
    public Optional<Document> get(String id) {
      try {
        return Optional.of(GSON.fromJson(send("GET", doc(id), null), Document.class));
      } catch (AsterException e) {
        if (e.status() == 404) {
          return Optional.empty();
        }
        throw e;
      }
    }

    /** Removes a document. */
    public void delete(String id) {
      send("DELETE", doc(id), null);
    }

    /** Returns the nearest documents, best first. */
    public List<Hit> search(float[] vector, SearchOptions options) {
      Map<String, Object> body = new LinkedHashMap<>();
      body.put("vector", vector);
      body.put("top_k", options.topK());
      if (options.efSearch() > 0) {
        body.put("ef_search", options.efSearch());
      }
      if (!options.tags().isEmpty()) {
        body.put("tags", options.tags());
      }
      return List.copyOf(
          GSON.fromJson(send("POST", path + "/search", body), SearchAnswer.class).hits);
    }

    /** Seals recent writes and waits for their index. */
    public void flush() {
      send("POST", path + "/flush", null);
    }

    /** Deletes the collection and its data. */
    public void drop() {
      send("DELETE", path, null);
    }
  }
}
