package dev.asterdb;

import static dev.asterdb.Filter.contains;
import static dev.asterdb.Filter.eq;
import static dev.asterdb.Filter.gt;
import static dev.asterdb.Filter.gte;
import static dev.asterdb.Filter.in;
import static dev.asterdb.Filter.isNull;
import static dev.asterdb.Filter.lt;
import static dev.asterdb.Filter.lte;
import static dev.asterdb.Filter.ne;
import static dev.asterdb.Filter.notIn;
import static dev.asterdb.Filter.notNull;
import static dev.asterdb.Filter.prefix;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.math.BigDecimal;
import java.time.Duration;
import java.time.temporal.ChronoUnit;
import java.util.Arrays;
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
          assertEquals(List.of("c"), ids(col.query(0, 1).tag("x").tag("y").fastTags().run()));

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
            new Kind(Metric.L2, Index.HNSW, Encoding.INT10, 0),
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
  void columns() {
    Collection col =
        aster
            .newCollection("java-columns")
            .dimension(2)
            .metric(Metric.L2)
            .column("title", ColumnType.STRING, c -> c.stemmer(Stemmer.ENGLISH).englishStopwords())
            .column("price", ColumnType.FLOAT)
            .column("stock", ColumnType.INT)
            .column("debt", ColumnType.BIGNUMBER)
            .column("brand", ColumnType.STRING)
            .column("extra", ColumnType.JSON)
            .column("terms", ColumnType.SPARSE)
            .create();
    try {
      Map<String, ColumnInfo> columns = col.info().columns();
      assertEquals(
          List.of("title", "price", "stock", "debt", "brand", "extra", "terms"),
          List.copyOf(columns.keySet()));
      assertEquals(new ColumnInfo(ColumnType.FLOAT), columns.get("price"));
      assertEquals(
          new ColumnInfo(
              ColumnType.STRING, true, Tokenizer.WORD, Stemmer.ENGLISH, List.of("_english_"), true,
              true, false, 1, 40, 0, 0, 1.2, 0.75),
          columns.get("title"));

      Map<String, Object> extra = Map.of("k \"q\"", Arrays.asList(1, null, 0.5, "ü😀\n", true));
      Document a =
          Document.builder("a")
              .vector(1, 0)
              .column("title", "The desk lamps")
              .column("price", 9.5)
              .column("stock", (1L << 53) + 1)
              .column("debt", new BigDecimal("12345678901234567890.50"))
              .column("brand", "acme")
              .column("extra", extra)
              .column("terms", SparseVector.of(Map.of(7, 1.5, 3, 0.5)))
              .timestamp(7)
              .build();
      col.upsert(a);
      col.upsertBatch(
          List.of(
              Document.builder("b")
                  .vector(2, 0)
                  .columns(Map.of("title", "Lamp", "price", 20, "brand", "acme"))
                  .build(),
              Document.builder("c")
                  .vector(3, 0)
                  .columns(Map.of("title", "chair", "brand", "say \"ü\"", "price", 15))
                  .column("extra", null)
                  .build(),
              Document.builder("d")
                  .vector(4, 0)
                  .column("terms", SparseVector.of(new long[] {3}, new float[] {2}))
                  .build()));

      for (boolean flushed : List.of(false, true)) {
        if (flushed) {
          col.flush();
        }
        Values stored = col.get("a").orElseThrow().columns();
        assertEquals("The desk lamps", stored.getString("title"));
        assertEquals(9.5, stored.getDouble("price"));
        assertEquals(9007199254740993L, stored.getLong("stock"));
        assertEquals(new BigDecimal("12345678901234567890.5"), stored.getDecimal("debt"));
        assertEquals(Values.plain(extra), stored.get("extra"));
        assertEquals(a.columns().getSparse("terms"), stored.getSparse("terms"));
        assertEquals(20.0, col.get("b").orElseThrow().columns().getDouble("price"));
        assertEquals("say \"ü\"", col.get("c").orElseThrow().columns().getString("brand"));

        assertEquals(List.of("b", "a"), ids(col.match("title", "the lamp").run()));
        assertEquals(List.of("a"), ids(col.match("title", "desk lamp", m -> m.all()).run()));
        SparseVector three = SparseVector.of(Map.of(3, 1));
        assertEquals(List.of("d", "a"), ids(col.match("terms", three).run()));
        Hit both =
            col.query(1, 0).weight(0.5).match("title", "chair", m -> m.weight(3)).run().get(0);
        assertEquals("c", both.id());
        assertEquals(Set.of("vector", "title"), both.scores().keySet());
        assertEquals(
            List.of("d"),
            ids(col.like("a").match("terms", three, m -> m.weight(50)).topK(1).run()));

        assertEquals(List.of("a", "c"), found(col, lt("price", 16)));
        assertEquals(List.of("b"), found(col, gt("price", 9.5).and(lte("price", 20)).and(eq("brand", "acme"))));
        assertEquals(List.of("c"), found(col, in("brand", "say \"ü\"").and(gte("price", 15))));
        assertEquals(List.of("c", "d"), found(col, eq("brand", "say \"ü\"").or(isNull("brand"))));
        assertEquals(List.of("a", "b"), found(col, notIn("brand", List.of("say \"ü\""))));
        assertEquals(List.of("a", "b", "c"), found(col, notNull("brand")));
        assertEquals(List.of("b", "c", "d"), found(col, isNull("extra")));
        assertEquals(List.of("a"), found(col, eq("stock", 9007199254740993L)));
        assertEquals(List.of(), found(col, eq("stock", 9007199254740992L)));
        assertEquals(List.of("a"), found(col, eq("debt", new BigDecimal("12345678901234567890.5"))));
        assertEquals(List.of("a", "b"), found(col, ne("title", "chair")));
        assertEquals(List.of("b"), found(col, prefix("title", "Lam")));
        assertEquals(List.of("a", "b"), found(col, contains("title", "am")));
        assertEquals(
            List.of("a"), ids(col.query(1, 0).where(lt("price", 16)).where(eq("brand", "acme")).run()));

        assertEquals(List.of("b", "c", "a", "d"), ids(col.query(1, 0).sort("-price").run()));
        assertEquals(
            List.of("b", "a", "c", "d"), ids(col.query(1, 0).sort("brand", "-price").run()));
        assertEquals(
            List.of("b", "a"), ids(col.query(1, 0).candidates(2).sort("-price").run()));
        Hit hit = col.query(1, 0).topK(1).select("stock", "terms").run().get(0);
        assertEquals(Set.of("stock", "terms"), hit.columns().asMap().keySet());
        assertEquals(9007199254740993L, hit.columns().getLong("stock"));
        assertEquals(a.columns().getSparse("terms"), hit.columns().getSparse("terms"));
        assertEquals(
            stored, col.query(1, 0).topK(1).select("*").run().get(0).columns());
        assertTrue(col.query(1, 0).run().get(0).columns().isEmpty());

        List<Group> groups =
            col.query(1, 0)
                .groupBy("brand", 2)
                .aggregate("n", Aggregate.count())
                .aggregate("priced", Aggregate.count("price"))
                .aggregate("cheapest", Aggregate.min("price"))
                .aggregate("dearest", Aggregate.max("price"))
                .aggregate("mean", Aggregate.avg("price"))
                .aggregate("stock", Aggregate.sum("stock"))
                .select("price")
                .runGroups();
        assertEquals(
            Arrays.asList("acme", "say \"ü\"", null), groups.stream().map(Group::value).toList());
        assertEquals(
            List.of(List.of("a", "b"), List.of("c"), List.of("d")),
            groups.stream().map(group -> ids(group.hits())).toList());
        assertEquals(2, groups.get(0).count());
        assertEquals(20.0, groups.get(0).hits().get(1).columns().getDouble("price"));
        assertEquals(
            Values.of(
                Map.of(
                    "n", 2, "priced", 2, "cheapest", 9.5, "dearest", 20, "mean", 14.75, "stock",
                    9007199254740993L)),
            groups.get(0).aggregates());
        assertEquals(null, groups.get(2).aggregates().getDouble("cheapest"));
        assertEquals(List.of("a", "c", "d"), ids(col.query(1, 0).groupBy("brand").run()));
        Group all =
            col.query(1, 0).aggregate("n", Aggregate.count()).runGroupsAsync().join().get(0);
        assertEquals(List.of("a", "b", "c", "d"), ids(all.hits()));
        assertEquals(null, all.value());
        assertEquals(4L, all.aggregates().getLong("n"));
        Group none =
            col.query(1, 0)
                .where(lt("price", 0))
                .aggregate("n", Aggregate.count())
                .runGroups()
                .get(0);
        assertEquals(List.of(0L, List.of()), List.of(none.count(), none.hits()));
        assertEquals(
            List.of(), col.query(1, 0).where(lt("price", 0)).groupBy("brand").runGroups());
      }
      assertThrows(IllegalStateException.class, () -> col.query(1, 0).runGroups());
      assertStatus(400, () -> found(col, eq("nope", 1)));
      Document unknown = Document.builder("x").vector(1, 0).column("nope", 1).build();
      assertStatus(400, () -> col.upsert(unknown));
    } finally {
      col.drop();
    }
  }

  private static List<String> found(Collection col, Filter filter) {
    return ids(col.query(1, 0).where(filter).run());
  }

  @Test
  void collectionsWithoutVectors() {
    Collection col =
        aster
            .newCollection("java-texts")
            .column(
                "body",
                ColumnType.TEXT,
                c ->
                    c.tokenizer(Tokenizer.PREFIX)
                        .stopwords("inc")
                        .englishStopwords()
                        .foldAccents(false)
                        .lowercase(true)
                        .turkish(true)
                        .minLength(2)
                        .maxLength(30)
                        .minPrefix(3)
                        .maxPrefix(10)
                        .k1(1.5)
                        .b(0.5))
            .create();
    try {
      CollectionInfo info = col.info();
      assertEquals(
          List.of(0, Metric.UNKNOWN, Index.UNKNOWN, Encoding.UNKNOWN, 1),
          List.of(
              info.dimension(), info.metric(), info.index(), info.encoding(), info.virtualNodes()));
      ColumnInfo body =
          new ColumnInfo(
              ColumnType.TEXT, true, Tokenizer.PREFIX, Stemmer.NONE, List.of("_english_", "inc"),
              true, false, true, 2, 30, 3, 10, 1.5, 0.5);
      assertEquals(Map.of("body", body), info.columns());
      assertTrue(aster.listCollections().contains(info));
      Document doc =
          Document.builder("1").column("body", "hello world").tag("t").timestamp(7).build();
      col.upsert(doc);
      col.upsertBatch(List.of(Document.builder("2").column("body", "word").build()));
      assertEquals(doc, col.get("1").orElseThrow());
      assertEquals(List.of("1"), ids(col.match("body", "Worl").run()));
      assertEquals(List.of("1"), ids(col.match("body", "wor").tag("t").run()));
      assertStatus(400, () -> col.query(1).run());
    } finally {
      col.drop();
    }
  }

  @Test
  void timeToLive() throws InterruptedException {
    Collection col =
        aster.newCollection("java-ttl").dimension(1).ttl(Duration.ofHours(1)).create();
    try {
      assertEquals(Duration.ofHours(1), col.info().ttl());
      col.upsert(Document.builder("hour").vector(1).build());
      col.upsert(Document.builder("short").vector(1).ttl(Duration.ofMillis(10)).build());
      col.upsert(Document.builder("stays").vector(1).ttl(Duration.ZERO).build());
      assertEquals(null, col.get("stays").orElseThrow().expiresAt());
      Document hour = col.get("hour").orElseThrow();
      long written = hour.timestamp() / 1_000_000;
      assertEquals(3600, hour.expiresAt().getEpochSecond() - written);
      assertEquals(hour.expiresAt().truncatedTo(ChronoUnit.MICROS), hour.expiresAt());
      assertTrue(col.get("short").isPresent());
      assertEquals(Duration.ZERO, col.configure().ttl(Duration.ZERO).apply().ttl());
      Thread.sleep(1100);
      assertTrue(col.get("short").isEmpty());
      assertEquals(Set.of("hour", "stays"), Set.copyOf(ids(col.query(1).run())));
      col.upsert(Document.builder("new").vector(1).build());
      assertEquals(null, col.get("new").orElseThrow().expiresAt());
    } finally {
      col.drop();
    }
  }

  @Test
  void queries() {
    AsterClient named =
        AsterClient.builder().url(System.getenv("ASTER_URL")).name("java tests & co").build();
    assertEquals(List.of(), named.queries("java tests & co"));
    assertEquals(0, named.stopQueries("java tests & co"));
    assertStatus(404, () -> named.stopQuery("nothing/there"));
    assertThrows(IllegalArgumentException.class, () -> AsterClient.builder().name("ü"));

    // Slow to look through, as all of it is in memory only.
    Collection col =
        named
            .newCollection("java-slow")
            .column("body", ColumnType.TEXT, c -> c.search())
            .create();
    try {
      col.upsertBatch(
          IntStream.range(0, 10_000)
              .mapToObj(i -> Document.builder("" + i).column("body", "a b c d e f g").build())
              .toList());
      Query slow = col.match("body", "a b c d e f g");
      for (boolean one : List.of(true, false)) {
        int stopped = 0;
        for (int round = 0; round < 200 && stopped == 0; round++) {
          List<CompletableFuture<List<Hit>>> searches =
              IntStream.range(0, 8).mapToObj(i -> slow.runAsync()).toList();
          List<RunningQuery> running = List.of();
          while (running.isEmpty() && !searches.stream().allMatch(CompletableFuture::isDone)) {
            running = aster.queries("java tests & co");
          }
          if (!running.isEmpty()) {
            RunningQuery query = running.get(0);
            assertEquals(
                List.of("java tests & co", "java-slow", "search"),
                List.of(query.client(), query.collection(), query.operation()));
            assertTrue(!query.id().isEmpty() && !query.running().isNegative());
            if (one) {
              try {
                aster.stopQuery(query.id());
              } catch (AsterException e) {
                assertEquals(404, e.status()); // it was done already
              }
            } else {
              aster.stopQueries("java tests & co");
            }
          }
          for (CompletableFuture<List<Hit>> search : searches) {
            try {
              search.join();
            } catch (CompletionException e) {
              assertEquals(499, ((AsterException) e.getCause()).status());
              stopped++;
            }
          }
        }
        assertTrue(stopped > 0);
      }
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

  @Test
  void metricsAndFailover() {
    String url = System.getenv("ASTER_URL");
    assertTrue(aster.metrics().contains("aster_build_info"));
    AsterClient.builder()
        .urls("http://127.0.0.1:1", url)
        .timeout(Duration.ofSeconds(1))
        .build()
        .health();
    String auth = System.getenv("ASTER_AUTH_URL");
    if (auth != null && !auth.isEmpty()) {
      assertStatus(
          401, () -> AsterClient.builder().urls(auth, url).build().usage());
    }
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
    assertEquals("east", cluster.nodes().get(2).datacenter());
    assertEquals("rack3", cluster.nodes().get(2).rack());
    assertTrue(cluster.settled());
    assertStatus(404, () -> client.removeNode("missing", true));
    Map<String, Integer> copies = Map.of("east", 1, "west", 1);
    Collection col =
        client
            .newCollection("java-cluster")
            .dimension(2)
            .metric(Metric.L2)
            .datacenters(copies)
            .writeConsistency(Consistency.EACH_QUORUM)
            .readConsistency(Consistency.LOCAL_QUORUM)
            .create();
    try {
      CollectionInfo info = col.info();
      assertEquals(2, info.replicationFactor());
      assertEquals(2, info.replicas().size());
      assertEquals(copies, info.datacenters());
      assertEquals(Consistency.EACH_QUORUM, info.writeConsistency());
      assertEquals(Consistency.LOCAL_QUORUM, info.readConsistency());
      Collection careful = col.withConsistency(Consistency.EACH_QUORUM);
      careful.upsert(Document.builder("a").vector(1, 0).build());
      careful.upsertBatch(List.of(Document.builder("b").vector(0, 1).build()));
      assertEquals(List.of("a", "b"), ids(careful.query(1, 0).run()));
      careful.delete("b");
      assertTrue(careful.get("b").isEmpty());
      info =
          col.configure()
              .maxVectors(100)
              .virtualNodes(2)
              .readConsistency(Consistency.LOCAL_ONE)
              .apply();
      assertEquals(2, info.replicationFactor());
      assertEquals(Consistency.LOCAL_ONE, info.readConsistency());
      assertEquals(2, info.resizingTo() == 0 ? info.virtualNodes() : info.resizingTo());
      Collection split =
          client.newCollection("java-parts").dimension(2).metric(Metric.L2).virtualNodes(8).create();
      try {
        assertEquals(8, split.info().virtualNodes());
        split.upsertBatch(
            IntStream.range(0, 50)
                .mapToObj(i -> Document.builder("" + i).vector(1, i).build())
                .toList());
        assertEquals(List.of("0", "1", "2"), ids(split.query(1, 0).topK(3).run()));
      } finally {
        split.drop();
      }
    } finally {
      col.drop();
    }
    assertEquals(new Cluster(false, "", List.of()), aster.cluster());
  }
}
