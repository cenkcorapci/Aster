package dev.asterdb;

/** How vectors are searched. */
public enum Index {
  /** A graph. The fastest, and the default. */
  HNSW,
  /** Groups of near vectors. Takes the least memory and is quick to build. */
  IVF,
  /** No index: exact, but reads every vector. */
  FLAT,
  /**
   * Only in a {@link CollectionInfo}: each named vector has its own index, or this client does not
   * know the index.
   */
  UNKNOWN
}
