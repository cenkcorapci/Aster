package dev.asterdb;

import java.time.Duration;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * The settings that can change while a collection is in use. Limits default to 0, which means
 * unlimited; requests over a limit fail with status 429.
 *
 * @param <T> the builder that extends this one
 */
public abstract sealed class SettingsBuilder<T extends SettingsBuilder<T>>
    permits CollectionBuilder, Configuration {
  final Map<String, Object> settings = new LinkedHashMap<>();

  SettingsBuilder() {}

  @SuppressWarnings("unchecked")
  final T set(String name, Object value) {
    settings.put(name, value);
    return (T) this;
  }

  /** {@link Query#efSearch} of searches that give none. Default 64. */
  public T hnswEfSearch(int ef) {
    return set("hnsw_ef_search", ef);
  }

  /**
   * {@link Query#probes} of searches that give none, for an {@link Index#IVF} index (server 1.7.0
   * or newer). Default: a tenth of the lists, at least 8.
   */
  public T ivfProbes(int lists) {
    return set("ivf_probes", lists);
  }

  /** Parts of a collection. Changing this on a running collection starts a resize. */
  public T virtualNodes(int parts) {
    return set("virtual_nodes", parts);
  }

  /** How many nodes of a cluster have a copy. */
  public T replicationFactor(int copies) {
    return set("replication_factor", copies);
  }

  /** Copy counts by data center. An empty map clears the policy. */
  public T datacenters(Map<String, Integer> copies) {
    return set("datacenters", Map.copyOf(copies));
  }

  /** How many copies in a cluster a write waits for. Default {@link Consistency#QUORUM}. */
  public T writeConsistency(Consistency level) {
    return set("write_consistency", level);
  }

  /** How many copies in a cluster a read or search asks. Default {@link Consistency#QUORUM}. */
  public T readConsistency(Consistency level) {
    return set("read_consistency", level);
  }

  /** Most documents the collection may hold. */
  public T maxVectors(long count) {
    return set("max_vectors", count);
  }

  /** Most memory for writes that are not on disk yet. */
  public T memoryBudgetBytes(long bytes) {
    return set("memory_budget_bytes", bytes);
  }

  /** Most searches per second. */
  public T maxQps(long searches) {
    return set("max_qps", searches);
  }

  /** Largest size of the vectors: count x dimension x 4 bytes. */
  public T storageQuotaBytes(long bytes) {
    return set("storage_quota_bytes", bytes);
  }

  /**
   * Documents written from now on vanish after this time, rounded up to seconds, unless they have
   * their own {@link Document.Builder#ttl} (server 1.9.0 or newer). Default zero: never.
   */
  public T ttl(Duration time) {
    return set("ttl_seconds", Json.seconds(time));
  }
}
