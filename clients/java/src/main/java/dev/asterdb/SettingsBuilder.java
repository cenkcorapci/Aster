package dev.asterdb;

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
  final Map<String, Long> settings = new LinkedHashMap<>();

  SettingsBuilder() {}

  @SuppressWarnings("unchecked")
  final T set(String name, long value) {
    settings.put(name, value);
    return (T) this;
  }

  /** {@link Query#efSearch} of searches that give none. Default 64. */
  public T hnswEfSearch(int ef) {
    return set("hnsw_ef_search", ef);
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
}
