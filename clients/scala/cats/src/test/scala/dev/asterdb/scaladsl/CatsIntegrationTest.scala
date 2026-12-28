package dev.asterdb.scaladsl

import cats.effect.IO
import cats.effect.unsafe.implicits.global
import cats.syntax.all._
import dev.asterdb.AsterException
import org.junit.jupiter.api.Assertions._
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable

/** Against a running server: ASTER_URL=http://127.0.0.1:8080 mvn test. */
@EnabledIfEnvironmentVariable(named = "ASTER_URL", matches = ".+")
class CatsIntegrationTest {
  private lazy val aster = AsterCats[IO](sys.env("ASTER_URL"))

  private def withCollection(name: String)(test: Collection[IO] => IO[Unit]): Unit =
    aster
      .createCollection(name, 2, Metric.L2)
      .bracket(test)(_.drop)
      .unsafeRunSync()

  @Test def roundTrip(): Unit = withCollection("cats-round-trip") { col =>
    val docs = (0 until 100).toList.map(i => Document(s"d$i", Seq(i.toFloat, 0f)).tagged("all"))
    for {
      _ <- aster.health
      _ <- col.upsertAll(docs)
      found <- docs.parTraverse(d => col.search(Query(d.vector).top(1).tagged("all")))
      stored <- col.get("d7")
      changed <- col.configure(Settings().withMaxVectors(500))
      listed <- aster.listCollections
      _ <- col.flush
      stats <- col.stats
      _ <- col.delete("d7")
      gone <- col.get("d7")
    } yield {
      assertEquals(docs.map(_.id), found.map(_.head.id))
      assertEquals(Some(docs(7).vector), stored.map(_.vector))
      assertEquals(None, gone)
      assertEquals(Some(500L), changed.settings.maxVectors)
      assertTrue(listed.contains(changed))
      assertEquals((100L, 0L), (stats.vectors, stats.bufferedDocuments))
    }
  }

  @Test def isLazyAndReportsErrors(): Unit = withCollection("cats-errors") { col =>
    val write = col.upsert(Document("a", Seq(1f, 1f)))
    for {
      before <- col.get("a")
      _ <- write *> write
      after <- col.get("a")
      wrong <- col.upsert(Document("bad", Seq(1f))).attempt
      missing <- aster.collection("cats-none").search(Query(Seq(1f))).attempt
    } yield {
      assertEquals((None, true), (before, after.isDefined))
      val statuses = List(wrong, missing).map {
        case Left(e: AsterException) => e.status
        case other => fail[Int](s"unexpected $other")
      }
      assertEquals(List(400, 404), statuses)
    }
  }
}
