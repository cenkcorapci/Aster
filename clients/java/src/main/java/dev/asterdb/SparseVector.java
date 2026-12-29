package dev.asterdb;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.SortedMap;
import java.util.TreeMap;

/**
 * The few values of a very wide vector that are not 0, as models like SPLADE write them. Immutable.
 *
 * <pre>{@code
 * SparseVector.of(Map.of(17, 0.8, 4211, 0.3));
 * SparseVector.of(new long[] {17, 4211}, new float[] {0.8f, 0.3f});
 * }</pre>
 */
public final class SparseVector {
  private final long[] indices; // ascending
  private final float[] values;

  private SparseVector(SortedMap<Long, Float> weights) {
    indices = new long[weights.size()];
    values = new float[weights.size()];
    int i = 0;
    for (Map.Entry<Long, Float> weight : weights.entrySet()) {
      indices[i] = weight.getKey();
      values[i++] = weight.getValue();
    }
  }

  /** Weights by index: whole numbers from 0 to 4,294,967,295. */
  public static SparseVector of(Map<? extends Number, ? extends Number> weights) {
    SortedMap<Long, Float> sorted = new TreeMap<>();
    weights.forEach((index, weight) -> put(sorted, index.longValue(), weight.floatValue()));
    return new SparseVector(sorted);
  }

  /** As many weights as indices, in any order. */
  public static SparseVector of(long[] indices, float[] values) {
    if (indices.length != values.length) {
      throw new IllegalArgumentException(
          indices.length + " indices, but " + values.length + " values");
    }
    SortedMap<Long, Float> sorted = new TreeMap<>();
    for (int i = 0; i < indices.length; i++) {
      put(sorted, indices[i], values[i]);
    }
    return new SparseVector(sorted);
  }

  private static void put(SortedMap<Long, Float> weights, long index, float weight) {
    if (index < 0 || index > 0xFFFFFFFFL) {
      throw new IllegalArgumentException("index out of range: " + index);
    }
    if (!Float.isFinite(weight)) {
      throw new IllegalArgumentException("not a finite number: " + weight);
    }
    if (weights.put(index, weight) != null) {
      throw new IllegalArgumentException("index given twice: " + index);
    }
  }

  /** The indices, ascending. A copy. */
  public long[] indices() {
    return indices.clone();
  }

  /** The weight of each of the {@link #indices}. A copy. */
  public float[] values() {
    return values.clone();
  }

  /** The weights by index, ascending. */
  public SortedMap<Long, Float> asMap() {
    SortedMap<Long, Float> weights = new TreeMap<>();
    for (int i = 0; i < indices.length; i++) {
      weights.put(indices[i], values[i]);
    }
    return Collections.unmodifiableSortedMap(weights);
  }

  /** As the server has it. */
  Map<String, Object> json() {
    List<Object> at = new ArrayList<>();
    List<Object> weights = new ArrayList<>();
    asMap()
        .forEach(
            (index, weight) -> {
              at.add(index);
              weights.add(Double.valueOf(weight.toString()));
            });
    return Map.of("indices", at, "values", weights);
  }

  @Override
  public boolean equals(Object other) {
    return other instanceof SparseVector v
        && Arrays.equals(indices, v.indices)
        && Arrays.equals(values, v.values);
  }

  @Override
  public int hashCode() {
    return 31 * Arrays.hashCode(indices) + Arrays.hashCode(values);
  }

  @Override
  public String toString() {
    return asMap().toString();
  }
}
