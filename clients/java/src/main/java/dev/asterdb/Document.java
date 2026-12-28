package dev.asterdb;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Objects;

/**
 * A stored vector.
 *
 * <pre>{@code
 * Document.builder("sku-1").vector(0.1f, 0.2f, 0.3f).tag("sale").metadata("Lamp").build();
 * }</pre>
 *
 * @param timestamp microseconds, the newest write wins; null means now
 */
public record Document(
    String id, float[] vector, List<String> tags, String metadata, Long timestamp) {

  /** Copies the tags; the vector is not copied. */
  public Document {
    Objects.requireNonNull(id, "id");
    Objects.requireNonNull(vector, "vector");
    tags = List.copyOf(tags);
    Objects.requireNonNull(metadata, "metadata");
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
        && Objects.equals(timestamp, d.timestamp);
  }

  @Override
  public int hashCode() {
    return Objects.hash(id, Arrays.hashCode(vector), tags, metadata, timestamp);
  }

  /** Builds a {@link Document}. */
  public static final class Builder {
    private final String id;
    private float[] vector;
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
      return new Document(id, vector, tags, metadata, timestamp);
    }
  }
}
