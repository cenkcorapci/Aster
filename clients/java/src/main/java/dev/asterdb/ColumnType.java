package dev.asterdb;

/** What a column holds (server 1.9.0 or newer). */
public enum ColumnType {
  /** A whole number of 64 bits. */
  INT,
  /** A number of 64 bits. */
  FLOAT,
  /** An exact decimal number of up to 100 digits, for money and ids beyond 64 bits. */
  BIGNUMBER,
  /** Up to 256 characters. */
  STRING,
  /** Up to 2,000 characters. */
  TEXT,
  /** Any JSON up to 64 KiB: maps, lists, strings, numbers and booleans. */
  JSON,
  /** A {@link SparseVector}. */
  SPARSE,
  /** Only in a {@link ColumnInfo}: this client does not know the type. */
  UNKNOWN
}
