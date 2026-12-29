package dev.asterdb;

import static org.junit.jupiter.api.Assertions.assertEquals;

import java.util.Map;
import org.junit.jupiter.api.Test;

/** Answers of older and newer servers than this client. */
class CollectionInfoTest {
  private static CollectionInfo read(String json) {
    return CollectionInfo.of((Map<?, ?>) Json.parse(json));
  }

  @Test
  void olderServer() {
    assertEquals(
        new CollectionInfo("a", 2, Metric.L2, 0, 0, 0, 0, 0, 0, 0),
        read("{\"name\":\"a\",\"dimension\":2,\"metric\":\"l2\"}"));
  }

  @Test
  void newerServer() {
    CollectionInfo info =
        read(
            "{\"name\":\"a\",\"metric\":\"new\",\"index\":\"new\",\"encoding\":\"new\","
                + "\"vectors\":{\"v\":{\"metric\":\"new\"}}}");
    assertEquals(Metric.UNKNOWN, info.metric());
    assertEquals(Index.UNKNOWN, info.index());
    assertEquals(Encoding.UNKNOWN, info.encoding());
    assertEquals(
        new VectorInfo(0, Metric.UNKNOWN, Index.UNKNOWN, Encoding.UNKNOWN, 0, 0, 0, 0, 0),
        info.vectors().get("v"));
  }
}
