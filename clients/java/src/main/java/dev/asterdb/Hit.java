package dev.asterdb;

/** A search result. A higher score is better for every metric. */
public record Hit(String id, double score) {}
