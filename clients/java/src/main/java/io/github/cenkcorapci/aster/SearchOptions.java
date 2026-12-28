package io.github.cenkcorapci.aster;

import java.util.List;

/**
 * Per-search settings.
 *
 * @param efSearch recall/latency knob; 0 uses the collection's default
 * @param tags only documents carrying these tags; empty for all
 */
public record SearchOptions(int topK, int efSearch, List<String> tags) {
  /** The {@code k} nearest documents with default settings. */
  public static SearchOptions topK(int k) {
    return new SearchOptions(k, 0, List.of());
  }

  public SearchOptions withEfSearch(int efSearch) {
    return new SearchOptions(topK, efSearch, tags);
  }

  public SearchOptions withTags(List<String> tags) {
    return new SearchOptions(topK, efSearch, tags);
  }
}
