package dev.asterdb;

import java.util.Map;

/**
 * A search result. A higher score is better for every metric.
 *
 * @param scores after a search over several named vectors, the score in each one the document has;
 *     otherwise empty
 */
public record Hit(String id, double score, Map<String, Double> scores) {
  /** Copies the scores. */
  public Hit {
    scores = Map.copyOf(scores);
  }

  /** A hit without scores per vector. */
  public Hit(String id, double score) {
    this(id, score, Map.of());
  }
}
