package dev.asterdb;

/** How many replicas in a cluster a request waits for (server 1.8.0 or newer). */
public enum Consistency {
  /** The fastest. A read may miss a write that has just been made. */
  ONE,
  /** More than half. Reads see all earlier writes if both use it. The default. */
  QUORUM,
  /** Every replica: fails while one of them is down. */
  ALL,
  /** One replica in the coordinator's data center. */
  LOCAL_ONE,
  /** More than half the replicas in the coordinator's data center. */
  LOCAL_QUORUM,
  /** A quorum in every data center that has replicas. */
  EACH_QUORUM,
  /** Only in a {@link CollectionInfo}: the server is not in a cluster. */
  UNKNOWN
}
