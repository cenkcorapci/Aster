package dev.asterdb;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;

/**
 * A stored vector, or several named ones.
 *
 * <pre>{@code
 * Document.builder("sku-1").vector(0.1f, 0.2f, 0.3f).tag("sale").metadata("Lamp").build();
 * Document.builder("sku-1").vector("title", title).vector("image", image).build();
 * }</pre>
 *
 * @param vector empty if the vectors are named
 * @param timestamp microseconds, the newest write wins; null means now
 * @param vectors the named vectors; empty if there is a single one
 */
public record Document(
    String id,
    float[] vector,
    List<String> tags,
    String metadata,
    Long timestamp,
    Map<String, float[]> vectors) {

  /** Copies the tags; the numbers are not copied. */
  public Document {
    Objects.requireNonNull(id, "id");
    Objects.requireNonNull(vector, "vector");
    tags = List.copyOf(tags);
    Objects.requireNonNull(metadata, "metadata");
    vectors = Map.copyOf(vectors);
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
            .allMatch(named -> Arrays.equals(named.getValue(), d.vectors.get(named.getKey())));
  }

  @Override
  public int hashCode() {
    return Objects.hash(
        id, Arrays.hashCode(vector), tags, metadata, timestamp, vectors.keySet());
  }

  /** Builds a {@link Document}. */
  public static final class Builder {
    private final String id;
    private float[] vector;
    private final Map<String, float[]> vectors = new LinkedHashMap<>();
    private final List<String> tags = new ArrayList<>();
    private String metadata = "";
    private Long timestamp;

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

    public Document build() {
      float[] single = vector == null && !vectors.isEmpty() ? new float[0] : vector;
      return new Document(id, single, tags, metadata, timestamp, vectors);
    }
  }
}
