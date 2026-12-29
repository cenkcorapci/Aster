package dev.asterdb;

/** How vectors are stored: the smaller, the less precise. */
public enum Encoding {
  /** 4 bytes per value, exact. The default. */
  FLOAT32,
  /** 2 bytes per value, practically exact. */
  FLOAT16,
  /** 1 byte per value, with a small loss. */
  INT8,
  /** 1 bit per value, with a large loss. */
  BINARY,
  /** 1 bit per value, exact. Always used for {@link Metric#HAMMING} and {@link Metric#JACCARD}. */
  BITS,
  /**
   * Only in a {@link CollectionInfo}: each named vector has its own encoding, or this client does
   * not know the encoding.
   */
  UNKNOWN
}
