package dev.asterdb;

/** What a word is, in a column with full-text search. */
public enum Tokenizer {
  /** Letters and digits; every Chinese, Japanese or Korean character by itself. The default. */
  WORD,
  /** Whatever is between spaces, for codes such as {@code AB-12/3}. */
  WHITESPACE,
  /** Like {@link #WORD}, and a word is also found by how it begins, for search as you type. */
  PREFIX,
  /** Only in a {@link ColumnInfo}: not searched, or this client does not know the tokenizer. */
  UNKNOWN
}
