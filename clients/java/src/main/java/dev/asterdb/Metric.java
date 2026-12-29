package dev.asterdb;

/** How vectors are compared. A higher score is better for all of them. */
public enum Metric {
  /** The cosine of the angle. The default. */
  COSINE,
  /** Minus the squared Euclidean distance. */
  L2,
  /** The dot product. */
  DOT,
  /** Minus the sum of absolute differences. */
  L1,
  /** Minus the number of differing values. For vectors of only 0 and 1. */
  HAMMING,
  /** Shared ones / ones in either. For vectors of only 0 and 1. */
  JACCARD,
  /**
   * Only in a {@link CollectionInfo}: each named vector has its own metric, or this client does not
   * know the metric.
   */
  UNKNOWN
}
