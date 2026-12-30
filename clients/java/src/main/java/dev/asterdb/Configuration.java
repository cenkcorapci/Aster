package dev.asterdb;

import java.util.concurrent.CompletableFuture;

/**
 * Changes the settings of a running collection; from {@link Collection#configure}. Everything else,
 * such as columns and the index type, is fixed when a collection is created.
 */
public final class Configuration extends SettingsBuilder<Configuration> {
  private final Collection collection;

  Configuration(Collection collection) {
    this.collection = collection;
  }

  /** Applies the changes and returns the new configuration. */
  public CollectionInfo apply() {
    return AsterClient.await(applyAsync());
  }

  /** Applies the changes and completes with the new configuration. */
  public CompletableFuture<CollectionInfo> applyAsync() {
    return collection.change(settings);
  }
}
