package dev.asterdb;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.util.List;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.function.Consumer;
import java.util.stream.IntStream;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable;
import org.junit.jupiter.api.function.Executable;

/**
 * Against a running server: ASTER_URL=http://127.0.0.1:8080 mvn test. With ASTER_AUTH_URL and
 * ASTER_AUTH_KEY also against one that needs a key.
 */
@EnabledIfEnvironmentVariable(named = "ASTER_URL", matches = ".+")
class IntegrationTest {
  private final AsterClient aster =
      AsterClient.builder().url(System.getenv("ASTER_URL") + "/").build();

  private void withCollection(String name, int dimension, Metric metric, Consumer<Collection> test) {
    Collection collection = aster.newCollection(name).dimension(dimension).metric(metric).create();
    try {
      test.accept(collection);
    } finally {
      collection.drop();
    }
  }

  private static List<String> ids(List<Hit> hits) {
    return hits.stream().map(Hit::id).toList();
  }

  private static void assertStatus(int status, Executable call) {
    assertEquals(status, assertThrows(AsterException.class, call).status());
  }

  @Test
  void roundTrip() {
    aster.health();
    withCollection(
        "java-round-trip",
        2,
        Metric.L2,
        col -> {
          Document first =
              Document.builder("a b")
                  .vector(1, 0.1f)
                  .tag("x")
                  .metadata("say \"hi\"\n😀")
                  .timestamp(7)
                  .build();
          col.upsert(first);
          col.upsertBatch(
              List.of(
                  Document.builder("b").vector(0, 1).build(),
                  Document.builder("c").vector(5, 5).tags(List.of("x", "y")).build()));
          assertEquals(first, col.get("a b").orElseThrow());

          assertEquals(List.of("b", "a b"), ids(col.query(0, 0.9f).topK(2).efSearch(64).run()));
          assertEquals(List.of("a b", "c"), ids(col.query(0, 1).tag("x").run()));
          assertEquals(List.of("c"), ids(col.query(0, 1).tag("x").tag("y").run()));

          col.flush();
          col.delete("b");
          assertTrue(col.get("b").isEmpty());
        });
  }

  @Test
  void futures() {
    withCollection(
        "java-async",
        2,
        Metric.L2,
        col -> {
          List<Document> docs =
              IntStream.range(0, 200)
                  .mapToObj(i -> Document.builder("d" + i).vector(i, 0).build())
                  .toList();
          List<CompletableFuture<List<Hit>>> found =
              col.upsertBatchAsync(docs)
                  .thenApply(
                      done -> docs.stream().map(d -> col.query(d.vector()).topK(1).runAsync()).toList())
                  .join();
          for (int i = 0; i < docs.size(); i++) {
            assertEquals("d" + i, found.get(i).join().get(0).id());
          }
          CompletionException e =
              assertThrows(
                  CompletionException.class,
                  () -> aster.collection("java-none").query(1).runAsync().join());
          assertEquals(404, ((AsterException) e.getCause()).status());
        });
  }

  @Test
  void configurationAndManagement() {
    Collection col =
        aster
            .newCollection("java-managed")
            .dimension(2)
            .metric(Metric.L2)
            .hnswM(8)
            .hnswEfConstruction(50)
            .maxVectors(1)
            .storageQuotaBytes(1_000_000)
            .create();
    try {
      CollectionInfo info =
          new CollectionInfo("java-managed", 2, Metric.L2, 8, 50, 64, 1, 0, 0, 1_000_000);
      assertEquals(info, col.info());
      assertTrue(aster.listCollections().contains(info));

      col.upsert(Document.builder("a").vector(1, 0).build());
      Document second = Document.builder("b").vector(0, 1).build();
      assertStatus(429, () -> col.upsert(second));
      CollectionInfo changed =
          col.configure()
              .maxVectors(0)
              .maxQps(1000)
              .memoryBudgetBytes(100_000_000)
              .hnswEfSearch(100)
              .apply();
      assertEquals(
          new CollectionInfo(
              "java-managed", 2, Metric.L2, 8, 50, 100, 0, 100_000_000, 1000, 1_000_000),
          changed);
      assertEquals(changed, col.infoAsync().join());
      col.upsert(second);
      assertStatus(400, () -> col.configure().apply());

      assertTrue(aster.flushAll() >= 1);
      assertEquals(0, col.stats().bufferedDocuments());
      col.delete("a");
      col.flush();
      col.compact();
      CollectionStats stats = col.stats();
      assertEquals(List.of(1L, 1L), List.of(stats.vectors(), stats.segments()));
      Usage usage = aster.usage();
      assertTrue(usage.collections() >= 1 && usage.vectors() >= 1 && usage.upserts() >= 2);
    } finally {
      col.drop();
    }
  }

  @Test
  void newestWriteWins() {
    withCollection(
        "java-newest",
        1,
        Metric.L2,
        col -> {
          col.upsert(Document.builder("a").vector(2).timestamp(20).build());
          col.upsert(Document.builder("a").vector(1).timestamp(10).build());
          assertEquals(2, col.get("a").orElseThrow().vector()[0]);
        });
  }

  @Test
  void escapesIds() {
    withCollection(
        "java-ids",
        1,
        Metric.L2,
        col -> {
          for (String id : List.of("pct%25", "ünï", "a+b", "x?y#z")) {
            col.upsert(Document.builder(id).vector(1).build());
            assertEquals(id, col.get(id).orElseThrow().id());
          }
        });
  }

  @Test
  void errors() {
    withCollection(
        "java-errors",
        2,
        Metric.COSINE,
        col -> {
          Document bad = Document.builder("bad").vector(1).build();
          assertStatus(400, () -> col.upsert(bad));
          // A batch is written as a whole or not at all.
          Document ok = Document.builder("ok").vector(1, 0).build();
          assertStatus(400, () -> col.upsertBatch(List.of(ok, bad)));
          assertTrue(col.get("ok").isEmpty());
          assertStatus(404, () -> aster.collection("java-none").query(1).run());
          assertStatus(0, () -> col.query(Float.NaN, 0).run());
          assertStatus(0, () -> AsterClient.builder().url("http://127.0.0.1:1").build().health());
        });
  }

  @Test
  @EnabledIfEnvironmentVariable(named = "ASTER_AUTH_URL", matches = ".+")
  void apiKey() {
    AsterClient.Builder builder = AsterClient.builder().url(System.getenv("ASTER_AUTH_URL"));
    assertStatus(401, () -> builder.build().newCollection("java-auth").dimension(1).create());
    builder.apiKey(System.getenv("ASTER_AUTH_KEY"));
    builder.build().newCollection("java-auth").dimension(1).create().drop();
  }
}
