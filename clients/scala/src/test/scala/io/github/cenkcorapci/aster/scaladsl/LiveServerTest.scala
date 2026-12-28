package io.github.cenkcorapci.aster.scaladsl

import org.junit.jupiter.api.Assertions._
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable

import scala.concurrent.ExecutionContext.Implicits.global
import scala.concurrent.duration._
import scala.concurrent.{Await, Future}

/** Needs a running server: ASTER_URL=http://127.0.0.1:8080 mvn test. */
@EnabledIfEnvironmentVariable(named = "ASTER_URL", matches = ".+")
class LiveServerTest {
  private def await[T](f: Future[T]): T = Await.result(f, 30.seconds)

  @Test def roundTrip(): Unit = {
    val client = AsterClient(sys.env("ASTER_URL"))
    await(client.health())
    val col = await(client.createCollection("scala-client", 2, "l2"))
    try {
      await(col.upsert(Document("a b", Array(1f, 0f), Seq("x"), "say \"hi\"")))
      await(col.upsertBatch(Seq(Document("b", Array(0f, 1f)), Document("c", Array(5f, 5f)))))
      val doc = await(col.get("a b")).get
      assertEquals((Seq(1f, 0f), Seq("x"), "say \"hi\""), (doc.vector.toSeq, doc.tags, doc.metadata))
      assertEquals(Seq("b", "a b"), await(col.search(Array(0f, 0.9f), topK = 2)).map(_.id))
      assertEquals(1, await(col.search(Array(0f, 1f), tags = Seq("x"))).size)
      await(col.flush())
      await(col.delete("b"))
      assertEquals(None, await(col.get("b")))
    } finally await(col.drop())
  }
}
