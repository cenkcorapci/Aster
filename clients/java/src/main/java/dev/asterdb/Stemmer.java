package dev.asterdb;

/** Which forms of a word are the same, in a column with full-text search. */
public enum Stemmer {
  /** Only the same word. The default. */
  NONE,
  /** <i>lamps</i> finds <i>lamp</i>. */
  ENGLISH,
  /** Only in a {@link ColumnInfo}: not searched, or this client does not know the stemmer. */
  UNKNOWN
}
