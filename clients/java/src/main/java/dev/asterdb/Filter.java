package dev.asterdb;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;

/**
 * Which values the columns of a document must have, for {@link Query#where}. Immutable.
 *
 * <pre>{@code
 * import static dev.asterdb.Filter.*;
 *
 * lt("price", 60).and(in("brand", "acme", "other"))
 * eq("brand", "acme").or(isNull("brand"))
 * }</pre>
 *
 * <p>Values are what {@link Values#of} takes. A missing value is only found by {@link #isNull}.
 */
public final class Filter {
  /** Alternatives, each with operators and their values by column. */
  private final List<Map<String, Map<String, Object>>> any;

  private Filter(List<Map<String, Map<String, Object>>> any) {
    this.any = any;
  }

  private static Filter of(String column, String operator, Object value) {
    Objects.requireNonNull(column, "column");
    Map<String, Object> condition = new LinkedHashMap<>();
    condition.put(operator, Values.plain(value));
    return new Filter(List.of(Map.of(column, condition)));
  }

  /** Equal; null: missing. */
  public static Filter eq(String column, Object value) {
    return of(column, "eq", value);
  }

  /** Not equal; null: not missing. */
  public static Filter ne(String column, Object value) {
    return of(column, "ne", value);
  }

  /** Less than. */
  public static Filter lt(String column, Object value) {
    return of(column, "lt", value);
  }

  /** Less than or equal. */
  public static Filter lte(String column, Object value) {
    return of(column, "lte", value);
  }

  /** Greater than. */
  public static Filter gt(String column, Object value) {
    return of(column, "gt", value);
  }

  /** Greater than or equal. */
  public static Filter gte(String column, Object value) {
    return of(column, "gte", value);
  }

  /** Any of these values. */
  public static Filter in(String column, Object... values) {
    return in(column, Arrays.asList(values));
  }

  /** Any of these values. */
  public static Filter in(String column, java.util.Collection<?> values) {
    return of(column, "in", values);
  }

  /** None of these values. */
  public static Filter notIn(String column, Object... values) {
    return notIn(column, Arrays.asList(values));
  }

  /** None of these values. */
  public static Filter notIn(String column, java.util.Collection<?> values) {
    return of(column, "not_in", values);
  }

  /** A string or text that begins like this. */
  public static Filter prefix(String column, String start) {
    return of(column, "prefix", start);
  }

  /** A string or text with this in it. */
  public static Filter contains(String column, String part) {
    return of(column, "contains", part);
  }

  /** No value. */
  public static Filter isNull(String column) {
    return eq(column, null);
  }

  /** Any value. */
  public static Filter notNull(String column) {
    return ne(column, null);
  }

  /**
   * Both.
   *
   * @throws IllegalArgumentException if both compare the same column in the same way with different
   *     values, which the server cannot do: use {@link #in} or {@link #notIn}
   */
  public Filter and(Filter other) {
    List<Map<String, Map<String, Object>>> both = new ArrayList<>();
    for (Map<String, Map<String, Object>> left : any) {
      for (Map<String, Map<String, Object>> right : other.any) {
        Map<String, Map<String, Object>> all = new LinkedHashMap<>();
        left.forEach((column, condition) -> all.put(column, new LinkedHashMap<>(condition)));
        right.forEach(
            (column, condition) -> {
              Map<String, Object> merged = all.computeIfAbsent(column, c -> new LinkedHashMap<>());
              condition.forEach(
                  (operator, value) -> {
                    if (merged.containsKey(operator)
                        && !Objects.equals(merged.get(operator), value)) {
                      throw new IllegalArgumentException(
                          "two conditions with " + operator + " for column " + column);
                    }
                    merged.put(operator, value);
                  });
            });
        both.add(all);
      }
    }
    return new Filter(both);
  }

  /** One of them, or both. */
  public Filter or(Filter other) {
    List<Map<String, Map<String, Object>>> either = new ArrayList<>(any);
    either.addAll(other.any);
    return new Filter(either);
  }

  Object json() {
    List<Object> alternatives = new ArrayList<>();
    for (Map<String, Map<String, Object>> all : any) {
      Map<String, Object> conditions = new LinkedHashMap<>();
      all.forEach(
          (column, condition) -> {
            // Only this short form is possible for json and sparse columns.
            boolean missing =
                condition.size() == 1
                    && condition.containsKey("eq")
                    && condition.get("eq") == null;
            conditions.put(column, missing ? null : condition);
          });
      alternatives.add(conditions);
    }
    return alternatives.size() == 1 ? alternatives.get(0) : alternatives;
  }

  @Override
  public String toString() {
    return json().toString();
  }
}
