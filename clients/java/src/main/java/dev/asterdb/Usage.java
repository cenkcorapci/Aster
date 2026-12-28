package dev.asterdb;

import java.util.Map;

/** Totals of a server. The operations are counted since it started. */
public record Usage(
    long collections, long vectors, long upserts, long deletes, long searches, long gets) {

  static Usage of(Map<?, ?> json) {
    return new Usage(
        Json.number(json, "collections"),
        Json.number(json, "vectors_estimate"),
        Json.number(json, "upserts"),
        Json.number(json, "deletes"),
        Json.number(json, "searches"),
        Json.number(json, "gets"));
  }
}
