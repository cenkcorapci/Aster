package dev.asterdb;

import java.util.Map;

/**
 * A number to work out for every group, for {@link Query#aggregate}: {@code Aggregate.min("price")}.
 * It is about the candidates of the search, not the whole collection.
 */
public final class Aggregate {
  final Object json;

  private Aggregate(Object json) {
    this.json = json;
  }

  /** How many documents. */
  public static Aggregate count() {
    return new Aggregate("count");
  }

  /** How many documents with a value in this column. */
  public static Aggregate count(String column) {
    return new Aggregate(Map.of("count", column));
  }

  /** The smallest value. */
  public static Aggregate min(String column) {
    return new Aggregate(Map.of("min", column));
  }

  /** The largest value. */
  public static Aggregate max(String column) {
    return new Aggregate(Map.of("max", column));
  }

  /** The sum. */
  public static Aggregate sum(String column) {
    return new Aggregate(Map.of("sum", column));
  }

  /** The mean. */
  public static Aggregate avg(String column) {
    return new Aggregate(Map.of("avg", column));
  }
}
