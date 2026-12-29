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
      both <- col.search(query.tagged("x").tagged("y"))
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

  @Test
  @EnabledIfEnvironmentVariable(named = "ASTER_CLUSTER_URL", matches = ".+")
  def cluster(): Unit = {
    val client = AsterClient(sys.env("ASTER_CLUSTER_URL"), apiKey = sys.env.get("ASTER_AUTH_KEY"))
    val settings = Settings()
      .withReplicationFactor(2)
      .withWriteConsistency(Consistency.All)
      .withReadConsistency(Consistency.One)
    await(for {
      cluster <- client.cluster
      col <- client.createCollection("scala-cluster", 2, Metric.L2, settings)
      careful = col.withConsistency(Consistency.All)
      result <- (for {
        info <- col.info
        _ <- careful.upsert(Document("a", Seq(1f, 0f)))
        stored <- careful.get("a")
        hits <- careful.search(Query(Seq(1f, 0f)))
        changed <- col.configure(
          Settings().withReplicationFactor(3).withReadConsistency(Consistency.Quorum)
        )
      } yield {
        assertEquals((true, "n1"), (cluster.enabled, cluster.nodeId))
        assertEquals(Seq("n1", "n2", "n3"), cluster.nodes.map(_.id))
        assertEquals(2, info.replicas.size)
        assertEquals(Some(2), info.settings.replicationFactor)
        assertEquals(Some(Consistency.All), info.settings.writeConsistency)
        assertEquals(Some(Consistency.One), info.settings.readConsistency)
        assertEquals((Some("a"), Seq("a")), (stored.map(_.id), hits.map(_.id)))
        assertEquals(Some(3), changed.settings.replicationFactor)
        assertEquals(Some(Consistency.Quorum), changed.settings.readConsistency)
      }).transform(Try(_))
      _ <- col.drop
    } yield result.get)
  }
}
