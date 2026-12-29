package dev.asterdb.scaladsl

import dev.asterdb.AsterException
import org.junit.jupiter.api.Assertions._
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable
import zio.{IO, Runtime, Unsafe, ZIO}

/** Against a running server: ASTER_URL=http://127.0.0.1:8080 mvn test. */
@EnabledIfEnvironmentVariable(named = "ASTER_URL", matches = ".+")
class ZioIntegrationTest {

  private def withCollection(name: String)(
      test: (AsterZio.Client, Collection[AsterZio.Result]) => IO[AsterException, Unit]
  ): Unit = withCollection(_.createCollection(name, 2, Metric.L2), test)

  private def withCollection(
      create: AsterZio.Client => AsterZio.Result[Collection[AsterZio.Result]],
      test: (AsterZio.Client, Collection[AsterZio.Result]) => IO[AsterException, Unit]
  ): Unit = {
    val program = for {
      aster <- ZIO.service[AsterZio.Client]
      _ <- ZIO.acquireReleaseWith(create(aster))(
        _.drop.orDie
      )(test(aster, _))
    } yield ()
    Unsafe.unsafe { implicit unsafe =>
      Runtime.default.unsafe
        .run(program.provide(AsterZio.layer(sys.env("ASTER_URL"))))
        .getOrThrowFiberFailure()
    }
  }

  @Test def roundTrip(): Unit = withCollection("zio-round-trip") { (aster, col) =>
    val docs = (0 until 100).toList.map(i => Document(s"d$i", Seq(i.toFloat, 0f)).tagged("all"))
    for {
      _ <- aster.health
      _ <- col.upsertAll(docs)
      found <- ZIO.foreachPar(docs)(d => col.search(Query(d.vector).top(1).tagged("all")))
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

  @Test def namedVectors(): Unit = {
    val title = "title" -> Seq(1f, 0f)
    val image = "image" -> Seq(1f, 0f, 0f)
    val vectors = Map(
      "title" -> VectorSettings(2),
      "image" -> VectorSettings(3, Metric.L2).withIndex(Index.Ivf)
    )
    withCollection(
      _.createCollection("zio-named", vectors),
      (_, col) =>
        for {
          _ <- col.upsertAll(
            Seq(
              Document.named("both", title, image),
              Document.named("title", title),
              Document.named("far", "title" -> Seq(-1f, 0f), "image" -> Seq(-1f, 0f, 0f))
            )
          )
          stored <- col.get("title")
          hits <- col.search(Query.named(title, image).weighted("image" -> 2).top(1))
          like <- col.search(Query.like("both").comparing("image"))
          changed <- col.configure(Settings().withIvfProbes(5))
        } yield {
          assertEquals(Some(Map(title)), stored.map(_.vectors))
          assertEquals(Seq("both"), hits.map(_.id))
          assertEquals(Set("title", "image"), hits.head.scores.keySet)
          assertEquals(Seq("far"), like.map(_.id))
          assertEquals(Some(5), changed.vectors("image").ivfProbes)
        }
    )
  }

  @Test def isLazyAndHasTypedErrors(): Unit = withCollection("zio-errors") { (aster, col) =>
    val write = col.upsert(Document("a", Seq(1f, 1f)))
    for {
      before <- col.get("a")
      _ <- write *> write
      after <- col.get("a")
      wrong <- col.upsert(Document("bad", Seq(1f))).either
      missing <- aster.collection("zio-none").search(Query(Seq(1f))).either
    } yield {
      assertEquals((None, true), (before, after.isDefined))
      // The error type is AsterException: no cast needed.
      assertEquals(
        List(Some(400), Some(404)),
        List(wrong.left.toOption.map(_.status), missing.left.toOption.map(_.status))
      )
    }
  }
}
