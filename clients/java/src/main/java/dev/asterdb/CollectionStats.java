package dev.asterdb;

import java.util.Map;

/**
 * Live numbers of a collection. Aster Cloud reports only {@code vectors} and {@code segments}.
 *
 * @param vectors includes deleted and replaced documents until they are compacted
 * @param bufferedDocuments documents that are not in a segment yet
 * @param compactionBacklog segments above the number the server aims for
 * @param mergePending whether segments will be merged once writes pause
 */
public record CollectionStats(
    long vectors,
    long segments,
    long bufferedDocuments,
    long writeMemoryBytes,
    long compactionBacklog,
    boolean mergePending) {

  static CollectionStats of(Map<?, ?> json) {
    return new CollectionStats(
        Json.number(json, "vectors_estimate"),
        Json.number(json, "segment_count"),
        Json.number(json, "memtable_rows"),
        Json.number(json, "write_memory_bytes"),
        Json.number(json, "compaction_backlog"),
        Boolean.TRUE.equals(json.get("idle_merge_pending")));
  }
}
