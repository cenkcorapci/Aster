package dev.asterdb.scaladsl

import dev.asterdb.AsterException
import org.junit.jupiter.api.Assertions._
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable

import scala.concurrent.ExecutionContext.Implicits.global
import scala.concurrent.duration._
import scala.concurrent.{Await, Future}
import scala.util.{Failure, Try}

/** Against a running server: ASTER_URL=http://127.0.0.1:8080 mvn test. With
  * ASTER_AUTH_URL and ASTER_AUTH_KEY also against one that needs a key.
  */
@EnabledIfEnvironmentVariable(named = "ASTER_URL", matches = ".+")
class IntegrationTest {
  private lazy val aster = AsterClient(sys.env("ASTER_URL"))

  private def await[T](f: Future[T]): T = Await.result(f, 30.seconds)

  private def withCollection(name: String, dimension: Int, metric: Metric = Metric.L2)(
      test: Collection[Future] => Future[Unit]
  ): Unit = await(for {
    col <- aster.createCollection(name, dimension, metric)
    result <- test(col).transform(Try(_))
    _ <- col.drop
  } yield result.get)

  private def failsWith(status: Int)(f: Future[_]): Unit =
    Await.ready(f, 30.seconds).value match {
      case Some(Failure(e: AsterException)) => assertEquals(status, e.status)
      case other => fail(s"unexpected $other")
    }

  @Test def roundTrip(): Unit = withCollection("scala-round-trip", 2) { col =>
    val first =
      Document("a b", Seq(1f, 0.1f)).tagged("x").describedAs("say \"hi\"\n😀").writtenAt(7)
    val query = Query(Seq(0f, 0.9f))
    for {
      _ <- aster.health
      _ <- col.upsert(first)
      _ <- col.upsertAll(Seq(Document("b", Seq(0f, 1f)), Document("c", Seq(5f, 5f), Seq("x", "y"))))
      stored <- col.get("a b")
      nearest <- col.search(query.top(2).exploring(64))
      tagged <- col.search(query.tagged("x"))
      both <- col.search(query.tagged("x").taggedFast("y"))
      _ <- col.flush
      _ <- col.delete("b")
      gone <- col.get("b")
    } yield {
      assertEquals(Some(first), stored)
      assertEquals(Seq("b", "a b"), nearest.map(_.id))
      assertEquals(Seq("a b", "c"), tagged.map(_.id))
      assertEquals(Seq("c"), both.map(_.id))
      assertEquals(None, gone)
    }
  }

  @Test def concurrentSearches(): Unit = withCollection("scala-concurrent", 2) { col =>
    val docs = (0 until 200).map(i => Document(s"d$i", Seq(i.toFloat, 0f)))
    for {
      _ <- col.upsertAll(docs)
      found <- Future.traverse(docs)(d => col.search(Query(d.vector).top(1)))
    } yield assertEquals(docs.map(_.id), found.map(_.head.id))
  }

  @Test def configurationAndManagement(): Unit = await {
    val settings = Settings().withHnswM(8).withHnswEfConstruction(50).withMaxVectors(1)
    def b(col: Collection[Future]) = col.upsert(Document("b", Seq(0f, 1f)))
    for {
      col <- aster.createCollection("scala-managed", 2, Metric.L2, settings)
      result <- (for {
        info <- col.info
        listed <- aster.listCollections
        _ <- col.upsert(Document("a", Seq(1f, 0f)))
        full <- b(col).failed
        changed <- col.configure(
          Settings(maxVectors = Some(0), maxQps = Some(1000))
            .withMemoryBudgetBytes(100000000)
            .withStorageQuotaBytes(1000000)
            .withHnswEfSearch(100)
        )
        after <- col.info
        _ <- b(col)
        fixed <- col.configure(settings).failed
        flushed <- aster.flushAll
        sealedStats <- col.stats
        _ <- col.delete("a")
        _ <- col.flush
        _ <- col.compact
        stats <- col.stats
        usage <- aster.usage
      } yield {
        val some = Settings(Some(8), Some(50), Some(64), Some(1), Some(0), Some(0), Some(0))
        assertEquals(CollectionInfo("scala-managed", 2, Metric.L2, some), info)
        assertTrue(listed.contains(info))
        assertEquals(429, full.asInstanceOf[AsterException].status)
        assertEquals(
          Settings(Some(8), Some(50), Some(100), Some(0), Some(100000000), Some(1000), Some(1000000)),
          changed.settings
        )
        assertEquals(changed, after)
        assertEquals(0, fixed.asInstanceOf[AsterException].status)
        assertTrue(flushed >= 1)
        assertEquals(0L, sealedStats.bufferedDocuments)
        assertEquals((1L, 1L), (stats.vectors, stats.segments))
        assertTrue(usage.upserts >= 2)
      }).transform(Try(_))
      _ <- col.drop
    } yield result.get
  }

  @Test def pagesAndSimilarDocuments(): Unit = withCollection("scala-pages", 2) { col =>
    val origin = Query(Seq(0f, 0f))
    for {
      _ <- col.upsertAll((0 until 4).map(i => Document(s"d$i", Seq(i.toFloat, 0f))))
      page <- col.search(origin.skipping(1).top(2))
      near <- col.search(origin.scoringAtLeast(-1.5))
      like <- col.search(Query.like("d0"))
      missing <- col.search(Query.like("nobody")).failed
    } yield {
      assertEquals(Seq("d1", "d2"), page.map(_.id))
      assertEquals(Seq("d0", "d1"), near.map(_.id))
      assertEquals(Seq("d1", "d2", "d3"), like.map { case Hit(id, _) => id })
      assertEquals(Map.empty, like.head.scores)
      assertEquals(404, missing.asInstanceOf[AsterException].status)
    }
  }

  @Test def namedVectors(): Unit = await {
    val vectors = Map(
      "title" -> VectorSettings(2),
      "image" -> VectorSettings(3, Metric.L2)
        .withIndex(Index.Ivf)
        .withEncoding(Encoding.Int8)
        .withIvfLists(4)
        .withIvfProbes(2),
      "graph" -> VectorSettings(1).withHnswM(8).withHnswEfConstruction(50).withHnswEfSearch(70)
    )
    val title = "title" -> Seq(1f, 0f)
    val image = "image" -> Seq(1f, 0f, 0f)
    val titleOnly = Document.named("title", title).writtenAt(7)
    val both =
      Document.named("both", "title" -> Seq(1f, 0.2f), "image" -> Seq(1f, 0f, 0.2f)).tagged("x")
    val far = Document.named("far", "title" -> Seq(-1f, 0f), "image" -> Seq(-1f, 0f, 0f))
    for {
      col <- aster.createCollection("scala-named", vectors, Settings().withHnswM(20))
      result <- (for {
        info <- col.info
        listed <- aster.listCollections
        changed <- col.configure(Settings().withIvfProbes(5))
        _ <- col.upsertAll(Seq(titleOnly, Document.named("image", image), both))
        _ <- col.upsert(far)
        stored <- col.get("title")
        one <- col.search(Query.named(title))
        two <- col.search(Query.named(title, image))
        weighted <- col.search(
          Query.named(title, image).weighted("image" -> 3).fusedBy(Fusion.Score)
        )
        like <- col.search(Query.like("both").comparing("image").probing(9))
        unnamed <- col.search(Query(Seq(1f, 0f))).failed
      } yield {
        assertEquals((6, Metric.Unknown, Index.Unknown), (info.dimension, info.metric, info.index))
        assertEquals(Some(0L), info.settings.maxVectors)
        val graph = Some(Index.Hnsw)
        val exact = Some(Encoding.Float32)
        assertEquals(
          Map(
            "title" -> VectorSettings(
              2, Metric.Cosine, graph, exact, Some(20), Some(128), Some(64)),
            "image" -> vectors("image"),
            "graph" -> vectors("graph").copy(index = graph, encoding = exact)
          ),
          info.vectors
        )
        assertTrue(listed.contains(info))
        assertEquals(Some(5), changed.vectors("image").ivfProbes)
        assertEquals(Some(titleOnly), stored)
        assertEquals(Seq("title", "both", "far"), one.map(_.id))
        assertEquals(("both", Set("title", "image")), (two.head.id, two.head.scores.keySet))
        assertEquals(Seq("both", "image", "far", "title"), weighted.map(_.id))
        assertEquals(Seq("image", "far"), like.map(_.id))
        assertEquals(400, unnamed.asInstanceOf[AsterException].status)
      }).transform(Try(_))
      _ <- col.drop
    } yield result.get
  }

  @Test def metricsIndexesAndEncodings(): Unit = {
    val ivf = Settings().withIndex(Index.Ivf).withIvfLists(2).withIvfProbes(1)
    val flat = Settings().withIndex(Index.Flat)
    for (
      (metric, settings, encoding, best) <- Seq(
        (Metric.L1, ivf.withEncoding(Encoding.Float16), Encoding.Float16, 0.0),
        (Metric.Dot, flat.withEncoding(Encoding.Int8), Encoding.Int8, 2.0),
        (Metric.L2, Settings().withEncoding(Encoding.Int10), Encoding.Int10, 0.0),
        (Metric.Cosine, Settings().withEncoding(Encoding.Binary), Encoding.Binary, 1.0),
        (Metric.Hamming, Settings(), Encoding.Bits, 0.0),
        (Metric.Jaccard, flat, Encoding.Bits, 1.0)
      )
    ) await(for {
      col <- aster.createCollection("scala-kinds", 4, metric, settings)
      result <- (for {
        _ <- col.upsertAll(
          Seq(Document("a", Seq(1f, 1f, 0f, 0f)), Document("b", Seq(0f, 1f, 1f, 1f)))
        )
        info <- col.info
        hits <- col.search(Query(Seq(1f, 1f, 0f, 0f)))
      } yield {
        assertEquals((metric, encoding), (info.metric, info.encoding))
        assertEquals(settings.index.getOrElse(Index.Hnsw), info.index)
        assertEquals(
          (settings.ivfLists, settings.ivfProbes),
          (info.settings.ivfLists, info.settings.ivfProbes)
        )
        assertEquals(Seq("a", "b"), hits.map(_.id))
        assertEquals(best, hits.head.score, 0.1)
      }).transform(Try(_))
      _ <- col.drop
    } yield result.get)
  }

  /** Runs the test with a new collection, and drops it. */
  private def using(create: Future[Collection[Future]])(
      test: Collection[Future] => Future[Unit]
  ): Unit = await(for {
    col <- create
    result <- test(col).transform(Try(_))
    _ <- col.drop
  } yield result.get)

  private val shop = Settings()
    .withColumn(
      "title",
      ColumnSettings(ColumnType.String)
        .searchable(TextSearch(stemmer = Stemmer.English, englishStopwords = true))
    )
    .withColumn("price", ColumnType.Float)
    .withColumn("stock", ColumnType.Int)
    .withColumn("debt", ColumnType.BigNumber)
    .withColumn("brand", ColumnType.String)
    .withColumn("extra", ColumnType.Json)
    .withColumn("terms", ColumnType.Sparse)

  private val lamps = Seq(
    Document("a", Seq(1f, 0f)).having(
      "title" -> "The desk lamps",
      "price" -> 9.5,
      "stock" -> ((1L << 53) + 1),
      "debt" -> BigDecimal("12345678901234567890.50"),
      "brand" -> "acme",
      "extra" -> Value.fields(
        "k \"q\"" -> Value.items(1, Value.Null, 0.5, "ü😀\n", true),
        "exact" -> BigDecimal("0.12345678901234567890123"),
        "none" -> Value.fields()
      ),
      "terms" -> Value.sparse(7 -> 1.5, 3 -> 0.5)
    ),
    Document("b", Seq(2f, 0f)).having("title" -> "Lamp", "price" -> 20, "brand" -> "acme"),
    Document("c", Seq(3f, 0f))
      .having("title" -> "chair", "price" -> 15, "brand" -> "say \"ü\"", "extra" -> Value.Null),
    Document("d", Seq(4f, 0f)).having("terms" -> Value.sparse(3L -> 2.0))
  )

  @Test def columns(): Unit = using(aster.createCollection("scala-columns", 2, Metric.L2, shop)) {
    col =>
      def ids(query: Query) = await(col.search(query)).map(_.id)
      val near = Query(Seq(1f, 0f))
      def found(filter: Filter) = ids(near.filteredBy(filter))
      val price = Column("price")
      val brand = Column("brand")
      for {
        _ <- col.upsert(lamps.head)
        _ <- col.upsertAll(lamps.tail)
        info <- col.info
        a <- col.get("a")
        b <- col.get("b")
        both <- col.search(near.weighing(0.5).matching(Match("title", "chair", weight = 3)))
        some <- col.search(near.top(1).selecting("stock", "terms"))
        all <- col.search(near.top(1).selecting("*"))
        groups <- col.searchGroups(
          near
            .groupedBy("brand", 2)
            .computing("n" -> Aggregate.Count, "cheapest" -> Aggregate.Min("price"))
            .computing("mean" -> Aggregate.Avg("price"), "stock" -> Aggregate.Sum("stock"))
            .computing("last" -> Aggregate.Max("title"), "k" -> Aggregate.CountOf("title"))
            .selecting("price")
        )
        one <- col.searchGroups(near.computing("n" -> Aggregate.Count))
      } yield {
        assertEquals(shop.columns, info.columns)
        val stored = a.get.columns
        assertEquals(
          lamps.head.columns + ("debt" -> Value.Text("12345678901234567890.5")),
          stored
        )
        assertEquals(Some(9007199254740993L), stored("stock").asLong)
        assertEquals(Some(BigDecimal("12345678901234567890.5")), stored("debt").asDecimal)
        assertEquals(Some(Map(3L -> 0.5f, 7L -> 1.5f)), stored("terms").asSparse)
        assertEquals(Some(20.0), b.get.columns("price").asDouble)
        assertEquals(None, b.get.columns.get("terms"))

        assertEquals(Seq("b", "a"), ids(Query.matching(Match("title", "the lamp"))))
        assertEquals(Seq("a"), ids(Query.matching(Match("title", "desk lamp", all = true))))
        assertEquals(Seq("d", "a"), ids(Query.matching(Match("terms", Value.sparse(3 -> 1.0)))))
        assertEquals(("c", Set("vector", "title")), (both.head.id, both.head.scores.keySet))

        assertEquals(Seq("a", "c"), found(price < 16))
        assertEquals(Seq("b"), found(price > 9.5 && price <= 20 && brand === "acme"))
        assertEquals(Seq("b", "c"), found(price >= 15))
        assertEquals(Seq("c"), found(brand.in("say \"ü\"", "nobody")))
        assertEquals(Seq("a", "b"), found(brand.notIn("say \"ü\"")))
        assertEquals(Seq("c"), found(brand =!= "acme"))
        assertEquals(Seq("d"), found(brand.isMissing))
        assertEquals(Seq("a", "b", "c"), found(brand.isPresent))
        assertEquals(Seq("b", "c", "d"), found(Column("extra").isMissing))
        assertEquals(Seq("a", "d"), found((brand === "acme" && price < 10) || brand.isMissing))
        assertEquals(Seq("a"), found(Column("stock") === 9007199254740993L))
        assertEquals(Nil, found(Column("stock") === 9007199254740992L))
        assertEquals(Seq("a"), found(Column("debt") === BigDecimal("12345678901234567890.5")))
        assertEquals(Seq("b"), found(Column("title").startsWith("Lam")))
        assertEquals(Seq("a", "b"), found(Column("title").contains("am")))
        assertEquals(Seq("a"), ids(near.filteredBy(price < 16).filteredBy(brand === "acme")))

        assertEquals(Seq("b", "c", "a", "d"), ids(near.sortedBy("-price")))
        assertEquals(Seq("b", "a"), ids(near.sortedBy("-price").among(2)))
        assertEquals(Set("stock", "terms"), some.head.columns.keySet)
        assertEquals(stored, all.head.columns)

        assertEquals(
          Seq(Some(Value.Text("acme")), Some(Value.Text("say \"ü\"")), None),
          groups.map(_.value)
        )
        assertEquals(Seq(Seq("a", "b"), Seq("c"), Seq("d")), groups.map(_.hits.map(_.id)))
        assertEquals(2L, groups.head.count)
        assertEquals(Some(20.0), groups.head.hits(1).columns("price").asDouble)
        assertEquals(
          Map[String, Value](
            "n" -> 2,
            "cheapest" -> 9.5,
            "mean" -> 14.75,
            "stock" -> 9007199254740993L,
            "last" -> "The desk lamps",
            "k" -> 2
          ),
          groups.head.aggregates
        )
        assertEquals(None, groups(2).aggregates.get("cheapest"))
        assertEquals(Seq("a", "c", "d"), ids(near.groupedBy("brand")))
        assertEquals((None, 4L), (one.head.value, one.head.count))
        assertEquals(Seq("a", "b", "c", "d"), one.head.hits.map(_.id))

        failsWith(400)(col.search(near.filteredBy(Column("nope") === 1)))
        failsWith(400)(col.upsert(Document("x", Seq(1f, 0f)).having("nope" -> 1)))
        failsWith(0)(col.search(near.filteredBy(brand =!= "a" && brand =!= "b")))
        failsWith(0)(col.search(Query.matching(Match("title", 5))))
        failsWith(0)(col.searchGroups(near))
        assertThrows(classOf[IllegalArgumentException], () => Column("price") < Double.NaN)
        ()
      }
  }

  @Test def collectionsWithoutVectors(): Unit = {
    val how = TextSearch(
      Tokenizer.Prefix,
      englishStopwords = true,
      stopwords = Seq("inc"),
      foldAccents = false,
      turkish = true,
      minLength = 2,
      maxLength = 30,
      minPrefix = 3,
      maxPrefix = 10,
      k1 = 1.5,
      b = 0.5
    )
    val settings =
      Settings().withColumn("body", ColumnSettings(ColumnType.Text).searchable(how))
    using(aster.createCollection("scala-texts", settings)) { col =>
      val doc = Document.columns("1", "body" -> "hello world").tagged("t").writtenAt(7)
      for {
        info <- col.info
        _ <- col.upsert(doc)
        stored <- col.get("1")
        hits <- col.search(Query.matching(Match("body", "Worl")).tagged("t"))
      } yield {
        assertEquals(settings.columns, info.columns)
        assertEquals((0, Metric.Unknown, 1), (info.dimension, info.metric, info.virtualNodes))
        assertEquals(Some(doc), stored)
        assertEquals(Seq("1"), hits.map(_.id))
      }
    }
  }

  @Test def timeToLive(): Unit =
    using(aster.createCollection("scala-ttl", 1, Metric.L2, Settings().withTtl(1.hour))) { col =>
      for {
        info <- col.info
        _ <- col.upsertAll(
          Seq(
            Document("hour", Seq(1f)),
            Document("short", Seq(1f)).expiringAfter(10.millis),
            Document("stays", Seq(1f)).expiringAfter(0.seconds)
          )
        )
        hour <- col.get("hour")
        stays <- col.get("stays")
        changed <- col.configure(Settings().withTtl(0.seconds))
        _ = Thread.sleep(1100)
        short <- col.get("short")
        hits <- col.search(Query(Seq(1f)))
        negative <- col.upsert(Document("x", Seq(1f)).expiringAfter(-1.second)).failed
      } yield {
        assertEquals(Some(1.hour), info.ttl)
        val written = hour.get.timestamp.get / 1000000
        assertEquals(3600L, hour.get.expiresAt.get.getEpochSecond - written)
        assertEquals(None, stays.get.expiresAt)
        assertEquals(None, changed.ttl)
        assertEquals(None, short)
        assertEquals(Set("hour", "stays"), hits.map(_.id).toSet)
        assertEquals(0, negative.asInstanceOf[AsterException].status)
      }
    }

  @Test def queries(): Unit = {
    val named = AsterClient(sys.env("ASTER_URL"), name = Some("scala tests"))
    await(for {
      mine <- named.queriesOf("scala tests")
      all <- named.queries
      stopped <- named.stopQueries("scala tests")
    } yield {
      assertEquals(Nil, mine)
      assertFalse(all.exists(_.client == "scala tests"))
      assertEquals(0L, stopped)
    })
    failsWith(404)(named.stopQuery("nothing"))
  }

  @Test def errors(): Unit = withCollection("scala-errors", 2, Metric.Cosine) { col =>
    val bad = Document("bad", Seq(1f))
    failsWith(400)(col.upsert(bad))
    failsWith(400)(col.upsertAll(Seq(Document("ok", Seq(1f, 0f)), bad)))
    failsWith(404)(aster.collection("scala-none").search(Query(Seq(1f))))
    failsWith(0)(col.search(Query(Seq(Float.NaN, 0f))))
    failsWith(0)(AsterClient("http://127.0.0.1:1").health)
    // A batch is written as a whole or not at all.
    col.get("ok").map(d => assertEquals(None, d))
  }

  @Test
  @EnabledIfEnvironmentVariable(named = "ASTER_AUTH_URL", matches = ".+")
  def apiKey(): Unit = {
    val url = sys.env("ASTER_AUTH_URL")
    failsWith(401)(AsterClient(url).createCollection("scala-auth", 1))
    val client = AsterClient(url, apiKey = sys.env.get("ASTER_AUTH_KEY"))
    await(client.createCollection("scala-auth", 1).flatMap(_.drop))
  }

  @Test def metricsAndFailover(): Unit = {
    val url = sys.env("ASTER_URL")
    assertTrue(await(aster.metrics).contains("aster_build_info"))
    await(AsterClient.of(Seq("http://127.0.0.1:1", url), timeout = 1.second).health)
    sys.env.get("ASTER_AUTH_URL").foreach { auth =>
      failsWith(401)(AsterClient.of(Seq(auth, url)).usage)
    }
  }

  @Test
  @EnabledIfEnvironmentVariable(named = "ASTER_CLUSTER_URL", matches = ".+")
  def cluster(): Unit = {
    val client = AsterClient(sys.env("ASTER_CLUSTER_URL"), apiKey = sys.env.get("ASTER_AUTH_KEY"))
    val copies = Map("west" -> 1, "east" -> 1)
    val settings = Settings()
      .withDatacenters(copies)
      .withWriteConsistency(Consistency.EachQuorum)
      .withReadConsistency(Consistency.LocalQuorum)
    await(for {
      cluster <- client.cluster
      missing <- client.removeNode("missing", force = true).failed
      col <- client.createCollection("scala-cluster", 2, Metric.L2, settings)
      careful = col.withConsistency(Consistency.EachQuorum)
      result <- (for {
        info <- col.info
        _ <- careful.upsert(Document("a", Seq(1f, 0f)))
        stored <- careful.get("a")
        hits <- careful.search(Query(Seq(1f, 0f)))
        changed <- col.configure(Settings().withVirtualNodes(2).withReadConsistency(Consistency.LocalOne))
        split <- client.createCollection(
          "scala-parts", 2, Metric.L2, Settings().withVirtualNodes(8))
        near <- (for {
          info <- split.info
          _ <- split.upsertAll((0 until 50).map(i => Document(s"$i", Seq(1f, i.toFloat))))
          hits <- split.search(Query(Seq(1f, 0f)).top(3))
        } yield (info.virtualNodes, hits.map(_.id))).transform(Try(_))
        _ <- split.drop
      } yield {
        assertEquals((true, "n1"), (cluster.enabled, cluster.nodeId))
        assertEquals(Seq("n1", "n2", "n3"), cluster.nodes.map(_.id))
        assertEquals(("east", "rack3"), (cluster.nodes.last.datacenter, cluster.nodes.last.rack))
        assertEquals(true, cluster.settled)
        assertEquals(404, missing.asInstanceOf[AsterException].status)
        assertEquals(2, info.replicas.size)
        assertEquals(Some(2), info.settings.replicationFactor)
        assertEquals(Some(copies), info.settings.datacenters)
        assertEquals(Some(Consistency.EachQuorum), info.settings.writeConsistency)
        assertEquals(Some(Consistency.LocalQuorum), info.settings.readConsistency)
        assertEquals(2, changed.resizingTo.getOrElse(changed.virtualNodes))
        assertEquals(Some(Consistency.LocalOne), changed.settings.readConsistency)
        assertEquals((Some("a"), Seq("a")), (stored.map(_.id), hits.map(_.id)))
        assertEquals((8, Seq("0", "1", "2")), near.get)
      }).transform(Try(_))
      _ <- col.drop
    } yield result.get)
  }
}
