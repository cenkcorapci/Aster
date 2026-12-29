package dev.asterdb;

/** How a search over several named vectors combines their scores. */
public enum Fusion {
  /** By the position a document has in each vector. The default. */
  RANK,
  /** By the weighted mean of the scores, each mapped to 0 to 1. */
  SCORE
}
