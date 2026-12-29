package dev.asterdb;

import java.util.List;
import java.util.Map;

/**
 * The configuration of a column; see {@link ColumnBuilder} for the settings. Those after {@code
 * search} are {@code UNKNOWN}, false, 0 and empty in a column without full-text search.
 *
 * @param stopwords {@code _english_} stands for the built-in list
 * @param minPrefix 0 unless the tokenizer is {@link Tokenizer#PREFIX}, like {@code maxPrefix}
 */
public record ColumnInfo(
    ColumnType type,
    boolean search,
    Tokenizer tokenizer,
    Stemmer stemmer,
    List<String> stopwords,
    boolean lowercase,
    boolean foldAccents,
    boolean turkish,
    int minLength,
    int maxLength,
    int minPrefix,
    int maxPrefix,
    double k1,
    double b) {

  /** Copies the stopwords. */
  public ColumnInfo {
    stopwords = List.copyOf(stopwords);
  }

  /** A column without full-text search. */
  public ColumnInfo(ColumnType type) {
    this(
        type, false, Tokenizer.UNKNOWN, Stemmer.UNKNOWN, List.of(), false, false, false, 0, 0, 0, 0,
        0, 0);
  }

  static ColumnInfo of(Map<?, ?> json) {
    return new ColumnInfo(
        Json.constant(json, "type", ColumnType.UNKNOWN),
        Boolean.TRUE.equals(json.get("search")),
        Json.constant(json, "tokenizer", Tokenizer.UNKNOWN),
        Json.constant(json, "stemmer", Stemmer.UNKNOWN),
        json.get("stopwords") instanceof List<?> list
            ? list.stream().map(String.class::cast).toList()
            : List.of(),
        Boolean.TRUE.equals(json.get("lowercase")),
        Boolean.TRUE.equals(json.get("fold_accents")),
        Boolean.TRUE.equals(json.get("turkish")),
        (int) Json.number(json, "min_length"),
        (int) Json.number(json, "max_length"),
        (int) Json.number(json, "min_prefix"),
        (int) Json.number(json, "max_prefix"),
        real(json, "k1"),
        real(json, "b"));
  }

  private static double real(Map<?, ?> json, String key) {
    return json.get(key) == null ? 0 : Double.parseDouble(json.get(key).toString());
  }
}
