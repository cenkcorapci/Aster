package dev.asterdb;

import java.util.LinkedHashMap;
import java.util.Map;

/** Options of a search in a column; from {@link Query#match}. */
public final class MatchBuilder {
  final Map<String, Object> request = new LinkedHashMap<>();

  MatchBuilder(String column, String kind, Object what) {
    request.put("column", column);
    request.put(kind, what);
  }

  /** How much it counts when there are several searches in one. Default 1. */
  public MatchBuilder weight(double weight) {
    request.put("weight", weight);
    return this;
  }

  /** Only documents with every word, instead of any. */
  public MatchBuilder all() {
    request.put("all", true);
    return this;
  }
}
