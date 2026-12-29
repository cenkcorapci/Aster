package dev.asterdb;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Configures a column; from {@link CollectionBuilder#column}. Everything here is about full-text
 * search in a {@link ColumnType#STRING} or {@link ColumnType#TEXT} column, and turns it on.
 */
public final class ColumnBuilder {
  private final Map<String, Object> settings = new LinkedHashMap<>();
  private final List<String> stopwords = new ArrayList<>();

  ColumnBuilder(ColumnType type) {
    settings.put("type", type);
  }

  private ColumnBuilder set(String name, Object value) {
    settings.put("search", true);
    settings.put(name, value);
    return this;
  }

  Map<String, Object> settings() {
    return settings;
  }

  /** Indexes the words, for {@link Collection#match} and {@link Query#match}. */
  public ColumnBuilder search() {
    return set("search", true);
  }

  /** Default {@link Tokenizer#WORD}. */
  public ColumnBuilder tokenizer(Tokenizer tokenizer) {
    return set("tokenizer", tokenizer);
  }

  /** Default {@link Stemmer#NONE}. */
  public ColumnBuilder stemmer(Stemmer stemmer) {
    return set("stemmer", stemmer);
  }

  /** Ignores these words too. */
  public ColumnBuilder stopwords(String... words) {
    stopwords.addAll(List.of(words));
    return set("stopwords", stopwords);
  }

  /** Ignores the usual English words, such as <i>the</i> and <i>of</i>. */
  public ColumnBuilder englishStopwords() {
    return stopwords("_english_");
  }

  /** Whether <i>Lamp</i> is <i>lamp</i>. Default true. */
  public ColumnBuilder lowercase(boolean on) {
    return set("lowercase", on);
  }

  /** Whether <i>café</i> is <i>cafe</i>. Default true. */
  public ColumnBuilder foldAccents(boolean on) {
    return set("fold_accents", on);
  }

  /** Whether I and İ are the capitals of ı and i. Default false. */
  public ColumnBuilder turkish(boolean on) {
    return set("turkish", on);
  }

  /** Shorter words are ignored. Default 1. */
  public ColumnBuilder minLength(int characters) {
    return set("min_length", characters);
  }

  /** Longer words are ignored. Default 40. */
  public ColumnBuilder maxLength(int characters) {
    return set("max_length", characters);
  }

  /** How much of a word {@link Tokenizer#PREFIX} needs. Default 2. */
  public ColumnBuilder minPrefix(int characters) {
    return set("min_prefix", characters);
  }

  /** How much of a word {@link Tokenizer#PREFIX} indexes. Default 12. */
  public ColumnBuilder maxPrefix(int characters) {
    return set("max_prefix", characters);
  }

  /** How much repeated words count. Default 1.2. */
  public ColumnBuilder k1(double k1) {
    return set("k1", k1);
  }

  /** How much long texts are held back. Default 0.75. */
  public ColumnBuilder b(double b) {
    return set("b", b);
  }
}
