package dev.asterdb;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.util.List;
import java.util.Map;
import java.util.Set;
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
  void pagesAndSimilarDocuments() {
    withCollection(
        "java-pages",
        2,
        Metric.COSINE,
        col -> {
          col.upsertBatch(
              List.of(
                  Document.builder("a").vector(1, 0).build(),
                  Document.builder("b").vector(1, 0.1f).build(),
                  Document.builder("c").vector(0, 1).build()));
          assertEquals(List.of("b", "c"), ids(col.query(1, 0).offset(1).run()));
          assertEquals(List.of("a", "b"), ids(col.query(1, 0).minScore(0.9).run()));
          assertEquals(List.of("b"), ids(col.like("a").topK(1).run()));
          assertEquals(Map.of(), col.like("a").run().get(0).scores());
          assertStatus(404, () -> col.like("nobody").run());
          assertStatus(0, () -> col.query(1, 0).minScore(Double.NaN).run());
        });
  }

  @Test
  void settingsOfNamedVectors() {
    Collection col =
        aster
            .newCollection("java-named-settings")
            .vector("plain", 2)
            .vector("graph", 1, v -> v.hnswM(8).hnswEfConstruction(50).hnswEfSearch(70))
            .vector("lists", 1, v -> v.index(Index.IVF).ivfLists(4).ivfProbes(2))
            .hnswM(20)
            .create();
    try {
      CollectionInfo info = col.info();
      assertEquals(4, info.dimension());
      assertEquals(
          Map.of(
              "plain",
              new VectorInfo(2, Metric.COSINE, Index.HNSW, Encoding.FLOAT32, 20, 128, 64, 0, 0),
              "graph",
              new VectorInfo(1, Metric.COSINE, Index.HNSW, Encoding.FLOAT32, 8, 50, 70, 0, 0),
              "lists",
              new VectorInfo(1, Metric.COSINE, Index.IVF, Encoding.FLOAT32, 0, 0, 0, 4, 2)),
          info.vectors());
    } finally {
      col.drop();
    }
  }

  @Test
  void namedVectors() {
    Collection col =
        aster
            .newCollection("java-named")
            .vector("title", 2)
            .vector(
                "image", 3, v -> v.metric(Metric.L2).index(Index.IVF).encoding(Encoding.INT8))
            .create();
    try {
      CollectionInfo info = col.info();
      assertEquals(5, info.dimension());
      assertEquals(
          List.of(Metric.UNKNOWN, Index.UNKNOWN, Encoding.UNKNOWN),
          List.of(info.metric(), info.index(), info.encoding()));
      assertEquals(
          new VectorInfo(3, Metric.L2, Index.IVF, Encoding.INT8, 0, 0, 0, 0, 0),
          info.vectors().get("image"));
      assertTrue(aster.listCollections().contains(info));
      assertEquals(5, col.configure().ivfProbes(5).apply().vectors().get("image").ivfProbes());

      Document both =
          Document.builder("both")
              .vector("title", 1, 0.2f)
              .vector("image", 1, 0, 0.2f)
              .tag("x")
              .build();
      Document title = Document.builder("title").vector("title", 1, 0).timestamp(7).build();
      col.upsertBatch(
          List.of(both, title, Document.builder("image").vector("image", 1, 0, 0).build()));
      col.upsert(
          Document.builder("far").vector("title", -1, 0).vector("image", -1, 0, 0).tag("x").build());
      assertEquals(title, col.get("title").orElseThrow());
      assertEquals(Set.of("title", "image"), col.get("both").orElseThrow().vectors().keySet());

      for (boolean flushed : List.of(false, true)) {
        if (flushed) {
          col.flush();
        }
        assertEquals(List.of("title", "both", "far"), ids(col.query("title", 1, 0).run()));
        List<Hit> hits = col.query("title", 1, 0).vector("image", 1, 0, 0).run();
        assertEquals("both", hits.get(0).id());
        for (Hit hit : hits) {
          Set<String> has =
              Set.of("title", "image").contains(hit.id())
                  ? Set.of(hit.id())
                  : Set.of("title", "image");
          assertEquals(has, hit.scores().keySet());
        }
        Map<String, float[]> near =
            Map.of("title", new float[] {1, 0}, "image", new float[] {1, 0, 0});
        assertEquals(
            List.of("both", "image", "far", "title"),
            ids(col.query(near).weight("image", 3).fusion(Fusion.SCORE).run()));
        assertEquals(
            List.of("image", "far"), ids(col.like("both").fields("image").probes(9).run()));
        assertEquals(List.of("far"), ids(col.like("both").tag("x").run()));
      }
      assertStatus(400, () -> col.query(1, 0).run());
      Document mixed = Document.builder("m").vector(1, 0).vector("title", 1, 0).build();
      assertStatus(400, () -> col.upsert(mixed));
    } finally {
      col.drop();
    }
  }

  @Test
  void metricsIndexesAndEncodings() {
    record Kind(Metric metric, Index index, Encoding encoding, double best) {}
    for (Kind kind :
        List.of(
            new Kind(Metric.L1, Index.IVF, Encoding.FLOAT16, 0),
            new Kind(Metric.DOT, Index.FLAT, Encoding.INT8, 5),
            new Kind(Metric.COSINE, Index.HNSW, Encoding.BINARY, 0.67),
            new Kind(Metric.HAMMING, Index.HNSW, Encoding.BITS, 0),
            new Kind(Metric.JACCARD, Index.FLAT, Encoding.BITS, 1))) {
      boolean bits = kind.encoding == Encoding.BITS;
      CollectionBuilder builder =
          aster.newCollection("java-kinds").dimension(4).metric(kind.metric).index(kind.index);
      if (!bits) {
        builder.encoding(kind.encoding);
      }
      if (kind.index == Index.IVF) {
        builder.ivfLists(2).ivfProbes(1);
      }
      Collection col = builder.create();
      try {
        float[] near = bits ? new float[] {1, 1, 0, 0} : new float[] {1, 2, 0, 0};
        col.upsert(Document.builder("a").vector(near).build());
        float[] far = bits ? new float[] {1, 1, 1, 0} : new float[] {-1, 2, 0, 0};
        col.upsert(Document.builder("b").vector(far).build());
        col.flush();
        CollectionInfo info = col.info();
        assertEquals(kind, new Kind(info.metric(), info.index(), info.encoding(), kind.best));
        if (kind.index == Index.IVF) {
          assertEquals(List.of(2, 1), List.of(info.ivfLists(), info.ivfProbes()));
          assertEquals(2, col.configure().ivfProbes(2).apply().ivfProbes());
        }
        List<Hit> hits = col.query(near).run();
        assertEquals(List.of("a", "b"), ids(hits));
        assertEquals(kind.best, hits.get(0).score(), 0.1);
      } finally {
        col.drop();
      }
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

  @Test
  @EnabledIfEnvironmentVariable(named = "ASTER_CLUSTER_URL", matches = ".+")
  void cluster() {
    AsterClient client =
        AsterClient.builder()
            .url(System.getenv("ASTER_CLUSTER_URL"))
            .apiKey(System.getenv("ASTER_AUTH_KEY"))
            .build();
    Cluster cluster = client.cluster();
    assertTrue(cluster.enabled());
    assertEquals("n1", cluster.nodeId());
    assertEquals(List.of("n1", "n2", "n3"), cluster.nodes().stream().map(Cluster.Node::id).toList());
    Collection col =
        client
            .newCollection("java-cluster")
            .dimension(2)
            .metric(Metric.L2)
            .replicationFactor(2)
            .writeConsistency(Consistency.ALL)
            .readConsistency(Consistency.ONE)
            .create();
    try {
      CollectionInfo info = col.info();
      assertEquals(2, info.replicationFactor());
      assertEquals(2, info.replicas().size());
      assertEquals(Consistency.ALL, info.writeConsistency());
      assertEquals(Consistency.ONE, info.readConsistency());
      Collection careful = col.withConsistency(Consistency.ALL);
      careful.upsert(Document.builder("a").vector(1, 0).build());
      careful.upsertBatch(List.of(Document.builder("b").vector(0, 1).build()));
      assertEquals(List.of("a", "b"), ids(careful.query(1, 0).run()));
      careful.delete("b");
      assertTrue(careful.get("b").isEmpty());
      info = col.configure().replicationFactor(3).readConsistency(Consistency.QUORUM).apply();
      assertEquals(3, info.replicationFactor());
      assertEquals(Consistency.QUORUM, info.readConsistency());
    } finally {
      col.drop();
    }
    assertEquals(new Cluster(false, "", List.of()), aster.cluster());
  }
}
