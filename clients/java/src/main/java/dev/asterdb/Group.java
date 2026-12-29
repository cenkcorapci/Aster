package dev.asterdb;

import java.util.List;

/**
 * Documents with the same value of the column in {@link Query#groupBy}.
 *
 * @param value of that column, as {@link Values#get} returns it; null for documents without one, and
 *     without {@code groupBy}
 * @param hits the best of them
 * @param count how many of the candidates were in it, those not among the hits too
 * @param aggregates what {@link Query#aggregate} asked for, of all of them
 */
public record Group(Object value, List<Hit> hits, long count, Values aggregates) {
  /** Copies the hits. */
  public Group {
    hits = List.copyOf(hits);
  }
}
