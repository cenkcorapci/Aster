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
}
