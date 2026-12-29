package dev.asterdb;

import java.time.Duration;
import java.util.Map;

/**
 * A search that is running; from {@link AsterClient#queries()}.
 *
 * @param id for {@link AsterClient#stopQuery}
 * @param client the {@link AsterClient.Builder#name} of who sent it, or empty
 */
public record RunningQuery(
    String id, String client, String collection, String operation, Duration running) {

  static RunningQuery of(Map<?, ?> json) {
    return new RunningQuery(
        (String) json.get("id"),
        (String) json.get("client"),
        (String) json.get("collection"),
        (String) json.get("operation"),
        Duration.ofMillis(Json.number(json, "running_ms")));
  }
}
