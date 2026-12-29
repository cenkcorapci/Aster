package dev.asterdb;

import java.time.Duration;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;

/**
 * A stored vector, or several named ones, and values in columns.
 *
 * <pre>{@code
 * Document.builder("sku-1").vector(0.1f, 0.2f, 0.3f).tag("sale").metadata("Lamp").build();
 * Document.builder("sku-1").vector("title", title).vector("image", image).build();
 * Document.builder("sku-1").vector(vector).column("price", 49.5).ttl(Duration.ofDays(7)).build();
 * }</pre>
 *
 * @param vector empty if the vectors are named, or if there are only columns
 * @param timestamp microseconds, the newest write wins; null means now
 * @param vectors the named vectors; empty if there is a single one
 * @param ttl after this time the document vanishes; zero: never, null: what the collection says. Not
 *     in documents from the server
 * @param expiresAt only in documents from the server: when it vanishes; null: never. Writing the
 *     document again starts its time again, with {@code ttl}
 */
public record Document(
    String id,
    float[] vector,
    List<String> tags,
    String metadata,
    Long timestamp,
    Map<String, float[]> vectors,
    Values columns,
    Duration ttl,
    Instant expiresAt) {

  /** Copies the tags; the numbers are not copied. */
  public Document {
    Objects.requireNonNull(id, "id");
    Objects.requireNonNull(vector, "vector");
    tags = List.copyOf(tags);
    Objects.requireNonNull(metadata, "metadata");
    vectors = Map.copyOf(vectors);
    Objects.requireNonNull(columns, "columns");
    if (ttl != null) {
      Json.seconds(ttl);
    }
  }

  /** A document without columns. */
  public Document(
      String id,
      float[] vector,
      List<String> tags,
      String metadata,
      Long timestamp,
      Map<String, float[]> vectors) {
    this(id, vector, tags, metadata, timestamp, vectors, Values.NONE, null, null);
  }

  /** A document with a single vector. */
  public Document(String id, float[] vector, List<String> tags, String metadata, Long timestamp) {
    this(id, vector, tags, metadata, timestamp, Map.of());
  }

  /** Starts a document. */
  public static Builder builder(String id) {
    return new Builder(id);
  }

  @Override
  public boolean equals(Object other) {
    return other instanceof Document d
        && id.equals(d.id)
        && Arrays.equals(vector, d.vector)
        && tags.equals(d.tags)
        && metadata.equals(d.metadata)
        && Objects.equals(timestamp, d.timestamp)
        && vectors.keySet().equals(d.vectors.keySet())
        && vectors.entrySet().stream()
            .allMatch(named -> Arrays.equals(named.getValue(), d.vectors.get(named.getKey())))
        && columns.equals(d.columns)
        && Objects.equals(ttl, d.ttl)
        && Objects.equals(expiresAt, d.expiresAt);
  }

  @Override
  public int hashCode() {
    return Objects.hash(
        id,
        Arrays.hashCode(vector),
        tags,
        metadata,
        timestamp,
        vectors.keySet(),
        columns,
        ttl,
        expiresAt);
  }

  /** Builds a {@link Document}. */
  public static final class Builder {
    private final String id;
    private float[] vector;
    private final Map<String, float[]> vectors = new LinkedHashMap<>();
    private final List<String> tags = new ArrayList<>();
    private String metadata = "";
    private Long timestamp;
    private final Map<String, Object> columns = new LinkedHashMap<>();
    private Duration ttl;

    private Builder(String id) {
      this.id = id;
    }

    public Builder vector(float... vector) {
      this.vector = vector;
      return this;
    }

    /**
     * Adds a named vector, for collections created with {@link CollectionBuilder#vector} (server
     * 1.7.0 or newer).
     */
    public Builder vector(String name, float... vector) {
      vectors.put(name, vector);
      return this;
    }

    /** Adds a tag. */
    public Builder tag(String tag) {
      tags.add(tag);
      return this;
    }

    /** Adds tags. */
    public Builder tags(List<String> tags) {
      this.tags.addAll(tags);
      return this;
    }

    /** Free text stored with the vector. */
    public Builder metadata(String text) {
      this.metadata = text;
      return this;
    }

    /** Microseconds; the newest write of a document wins. Default: now. */
    public Builder timestamp(long microseconds) {
      this.timestamp = microseconds;
      return this;
    }

    /**
     * A value for a column of the collection (server 1.9.0 or newer): {@code column("price", 49.5)}.
     * Exact decimals are a {@link java.math.BigDecimal}, sparse vectors a {@link SparseVector}, and
     * json columns take maps, lists, strings, numbers and booleans. Null is no value.
     */
    public Builder column(String name, Object value) {
      columns.put(name, value);
      return this;
    }

    /** Values for several columns. */
    public Builder columns(Map<String, ?> values) {
      columns.putAll(values);
      return this;
    }

    /**
     * The document vanishes after this time, rounded up to seconds (server 1.9.0 or newer). Zero:
     * never. Default: what the collection says.
     */
    public Builder ttl(Duration time) {
      this.ttl = time;
      return this;
    }

    /**
     * Makes the document. It needs a vector or, in a collection without them, a column.
     *
     * @throws IllegalArgumentException if a column has a value that {@link Values#of} does not take
     */
    public Document build() {
      boolean optional = !vectors.isEmpty() || !columns.isEmpty();
      float[] single = vector == null && optional ? new float[0] : vector;
      return new Document(
          id, single, tags, metadata, timestamp, vectors, Values.of(columns), ttl, null);
    }
  }
}
