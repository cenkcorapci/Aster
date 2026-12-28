package io.github.cenkcorapci.aster;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.util.List;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable;

/** Needs a running server: ASTER_URL=http://127.0.0.1:8080 mvn test. */
@EnabledIfEnvironmentVariable(named = "ASTER_URL", matches = ".+")
class LiveServerTest {
  @Test
  void roundTrip() {
    AsterClient client = new AsterClient(System.getenv("ASTER_URL"));
    client.health();
    AsterClient.Collection col = client.createCollection("java-client", 2, "l2");
    try {
      col.upsert(new Document("a b", new float[] {1, 0}, List.of("x"), "say \"hi\""));
      col.upsertBatch(
          List.of(
              new Document("b", new float[] {0, 1}), new Document("c", new float[] {5, 5})));
      Document doc = col.get("a b").orElseThrow();
      assertArrayEquals(new float[] {1, 0}, doc.vector());
      assertEquals("say \"hi\"", doc.metadata());
      assertEquals(List.of("x"), doc.tags());

      List<Hit> hits = col.search(new float[] {0, 0.9f}, SearchOptions.topK(2));
      assertEquals(List.of("b", "a b"), hits.stream().map(Hit::id).toList());
      SearchOptions tagged = SearchOptions.topK(5).withTags(List.of("x"));
      assertEquals(1, col.search(new float[] {0, 1}, tagged).size());

      col.flush();
      col.delete("b");
      assertTrue(col.get("b").isEmpty());
      AsterException e =
          assertThrows(
              AsterException.class, () -> col.upsert(new Document("bad", new float[] {1})));
      assertEquals(400, e.status());
    } finally {
      col.drop();
    }
  }
}
