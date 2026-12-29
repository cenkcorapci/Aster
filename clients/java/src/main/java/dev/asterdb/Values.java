package dev.asterdb;

import java.lang.reflect.Array;
import java.math.BigDecimal;
import java.math.BigInteger;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Values by name: the columns of a {@link Document} or a {@link Hit}, or the aggregates of a {@link
 * Group}. Immutable. Names without a value give null.
 *
 * <pre>{@code
 * Double price = hit.columns().getDouble("price");
 * }</pre>
 *
 * <p>Prefer the methods with a type. The server writes the float 20.0 as {@code 20}, and exact
 * decimals as text, which these convert. Two {@code Values} are equal if their numbers are, whatever
 * their Java types.
 */
public final class Values {
  static final Values NONE = new Values(Map.of());

  private final Map<String, Object> values;

  private Values(Map<String, Object> values) {
    this.values = values;
  }

  /**
   * Takes strings, booleans, numbers of the JDK, {@link SparseVector}s, and maps, lists and arrays
   * of them. Leaves out nulls.
   *
   * @throws IllegalArgumentException for anything else, and for NaN and infinite numbers
   */
  public static Values of(Map<String, ?> values) {
    Map<String, Object> copy = new LinkedHashMap<>();
    values.forEach(
        (name, value) -> {
          if (value != null) {
            copy.put(name, plain(value));
          }
        });
    return copy.isEmpty() ? NONE : new Values(Collections.unmodifiableMap(copy));
  }

  /** Those of a JSON object; none if there is none. */
  static Values read(Object json) {
    if (!(json instanceof Map<?, ?> object)) {
      return NONE;
    }
    Map<String, Object> named = new LinkedHashMap<>();
    object.forEach((name, value) -> named.put((String) name, value));
    return of(named);
  }

  /**
   * An immutable copy of a value, made of null, String, Boolean, Long, BigInteger, Double,
   * BigDecimal, SparseVector, Map and List only.
   */
  static Object plain(Object value) {
    if (value == null
        || value instanceof String
        || value instanceof Boolean
        || value instanceof Long
        || value instanceof BigDecimal
        || value instanceof SparseVector) {
      return value;
    }
    if (value instanceof Json.Literal number) {
      return number.value();
    }
    if (value instanceof Integer || value instanceof Short || value instanceof Byte) {
      return ((Number) value).longValue();
    }
    if (value instanceof BigInteger number) {
      return number.bitLength() < Long.SIZE ? (Object) number.longValue() : number;
    }
    if (value instanceof Double || value instanceof Float) {
      if (!Double.isFinite(((Number) value).doubleValue())) {
        throw new IllegalArgumentException("not a finite number: " + value);
      }
      // 0.1f means 0.1, not 0.10000000149011612.
      return value instanceof Float ? (Object) Double.valueOf(value.toString()) : value;
    }
    if (value instanceof CharSequence || value instanceof Character) {
      return value.toString();
    }
    if (value instanceof Map<?, ?> map) {
      Map<String, Object> copy = new LinkedHashMap<>();
      map.forEach((name, member) -> copy.put(String.valueOf(name), plain(member)));
      return Collections.unmodifiableMap(copy);
    }
    if (value instanceof java.util.Collection<?> items) {
      List<Object> copy = new ArrayList<>(items.size());
      items.forEach(item -> copy.add(plain(item)));
      return Collections.unmodifiableList(copy);
    }
    if (value.getClass().isArray()) {
      List<Object> copy = new ArrayList<>();
      for (int i = 0; i < Array.getLength(value); i++) {
        copy.add(plain(Array.get(value, i)));
      }
      return Collections.unmodifiableList(copy);
    }
    throw new IllegalArgumentException("not a value for a column: " + value.getClass().getName());
  }

  /**
   * As the server wrote it: a String, Boolean, Map, List or number. Whole numbers are a Long, or a
   * BigInteger if they are larger, and others a Double, or a BigDecimal if that would lose digits.
   * In a document made here, decimals and sparse vectors are what they were given as.
   */
  public Object get(String name) {
    return values.get(name);
  }

  /** Of a string, text or bignumber column. */
  public String getString(String name) {
    Object value = values.get(name);
    return value instanceof BigDecimal number ? number.toPlainString() : (String) value;
  }

  /**
   * Of an int column.
   *
   * @throws ArithmeticException if it is not a whole number of 64 bits
   */
  public Long getLong(String name) {
    BigDecimal number = getDecimal(name);
    return number == null ? null : (Long) number.longValueExact();
  }

  /** Of a float column. */
  public Double getDouble(String name) {
    if (values.get(name) instanceof Double number) {
      return number;
    }
    BigDecimal number = getDecimal(name);
    return number == null ? null : (Double) number.doubleValue();
  }

  /**
   * The exact number, of a bignumber column or any other with numbers.
   *
   * @throws NumberFormatException if it is not a number
   */
  public BigDecimal getDecimal(String name) {
    Object value = values.get(name);
    return value == null ? null : decimal(value);
  }

  private static BigDecimal decimal(Object value) {
    return value instanceof BigDecimal number ? number : new BigDecimal(value.toString());
  }

  /**
   * Of a sparse column.
   *
   * @throws IllegalArgumentException if it is not a sparse vector
   */
  public SparseVector getSparse(String name) {
    Object value = values.get(name);
    if (value == null || value instanceof SparseVector) {
      return (SparseVector) value;
    }
    if (value instanceof Map<?, ?> json
        && json.get("indices") instanceof List<?> indices
        && json.get("values") instanceof List<?> weights) {
      long[] at = new long[indices.size()];
      for (int i = 0; i < at.length; i++) {
        at[i] = decimal(indices.get(i)).longValueExact();
      }
      float[] weight = new float[weights.size()];
      for (int i = 0; i < weight.length; i++) {
        weight[i] = Float.parseFloat(weights.get(i).toString());
      }
      return SparseVector.of(at, weight);
    }
    throw new IllegalArgumentException(name + " is not a sparse vector");
  }

  /** All that are there, as {@link #get} returns them. Unmodifiable. */
  public Map<String, Object> asMap() {
    return values;
  }

  /** Whether there are none. */
  public boolean isEmpty() {
    return values.isEmpty();
  }

  /** With numbers as decimals without trailing zeros, and sparse vectors as the server has them. */
  private static Object comparable(Object value) {
    if (value instanceof Number) {
      return decimal(value).stripTrailingZeros();
    }
    if (value instanceof SparseVector sparse) {
      return comparable(sparse.json());
    }
    if (value instanceof Map<?, ?> map) {
      Map<Object, Object> out = new LinkedHashMap<>();
      map.forEach((name, member) -> out.put(name, comparable(member)));
      return out;
    }
    if (value instanceof List<?> list) {
      List<Object> out = new ArrayList<>();
      list.forEach(item -> out.add(comparable(item)));
      return out;
    }
    return value;
  }

  @Override
  public boolean equals(Object other) {
    return other instanceof Values v && comparable(values).equals(comparable(v.values));
  }

  @Override
  public int hashCode() {
    return comparable(values).hashCode();
  }

  @Override
  public String toString() {
    return values.toString();
  }
}
