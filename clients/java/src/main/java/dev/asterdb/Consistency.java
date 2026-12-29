package dev.asterdb;

/** How many replicas in a cluster a request waits for (server 1.8.0 or newer). */
public enum Consistency {
  /** The fastest. A read may miss a write that has just been made. */
  ONE,
  /** More than half. Reads see all earlier writes if both use it. The default. */
  QUORUM,
  /** Every replica: fails while one of them is down. */
  ALL,
  /** Only in a {@link CollectionInfo}: the server is not in a cluster. */
  UNKNOWN
}
