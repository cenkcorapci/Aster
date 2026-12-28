package io.github.cenkcorapci.aster;

import java.util.List;

/**
 * A stored vector.
 *
 * @param timestamp microseconds, the newest write wins; null means now
 */
public record Document(
    String id, float[] vector, List<String> tags, Long timestamp, String metadata) {
  /** A document written with the current time. */
  public Document(String id, float[] vector, List<String> tags, String metadata) {
    this(id, vector, tags, null, metadata);
  }

  /** A document without tags or metadata. */
  public Document(String id, float[] vector) {
    this(id, vector, List.of(), null, "");
  }
}
