package dev.asterdb;

import java.util.Map;

/**
 * A search result. A higher score is better for every metric.
 *
 * @param scores after several searches in one, the score in each vector and column the document has;
 *     otherwise empty. {@code vector} is the vector without a name
 * @param columns those that {@link Query#select} asked for
 */
public record Hit(String id, double score, Map<String, Double> scores, Values columns) {
  /** Copies the scores. */
  public Hit {
    scores = Map.copyOf(scores);
  }

  /** A hit without columns. */
  public Hit(String id, double score, Map<String, Double> scores) {
    this(id, score, scores, Values.NONE);
  }

  /** A hit without scores per vector. */
  public Hit(String id, double score) {
    this(id, score, Map.of());
  }
}
