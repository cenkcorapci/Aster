package dev.asterdb;

import java.util.Locale;

/** How vectors are compared. A higher score is better for all of them. */
public enum Metric {
  COSINE,
  L2,
  DOT;

  /** The name in the HTTP API. */
  String wireName() {
    return name().toLowerCase(Locale.ROOT);
  }

  static Metric of(String wireName) {
    return valueOf(wireName.toUpperCase(Locale.ROOT));
  }
}
