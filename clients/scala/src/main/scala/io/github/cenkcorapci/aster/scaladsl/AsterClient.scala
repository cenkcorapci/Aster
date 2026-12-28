package io.github.cenkcorapci.aster.scaladsl

import java.time.{Duration => JavaDuration}

import scala.concurrent.duration._
import scala.concurrent.{blocking, ExecutionContext, Future}
import scala.jdk.CollectionConverters._
import scala.jdk.OptionConverters._

import io.github.cenkcorapci.{aster => java}

/** A stored vector. The newest timestamp (microseconds) wins; None means now. */
final case class Document(
    id: String,
    vector: Array[Float],
    tags: Seq[String] = Nil,
    metadata: String = "",
    timestamp: Option[Long] = None
)

/** A search result. A higher score is better for every metric. */
final case class Hit(id: String, score: Double)

/** Client for the Aster vector database over the HTTP JSON API: a thin layer on
  * the Java client. Requests block a thread of the given execution context.
  *
  * {{{
  * val client = AsterClient("http://127.0.0.1:8080")
  * for {
  *   products <- client.createCollection("products", 384)
  *   _        <- products.upsert(Document("doc-1", vector, tags = Seq("electronics")))
  *   hits     <- products.search(query, topK = 10)
  * } yield hits
  * }}}
  *
  * Failed requests fail the future with `AsterException`.
  */
final class AsterClient private (underlying: java.AsterClient)(implicit ec: ExecutionContext) {

  /** Completes when the server answers. */
  def health(): Future[Unit] = Future(blocking(underlying.health()))

  /** Creates a collection, or returns the existing one of that name.
    * `metric` is "cosine", "l2" or "dot".
    */
  def createCollection(name: String, dimension: Int, metric: String = "cosine"): Future[Collection] =
    Future(blocking(new Collection(underlying.createCollection(name, dimension, metric))))

  /** A handle; performs no I/O. */
  def collection(name: String): Collection = new Collection(underlying.collection(name))
}

object AsterClient {
  def apply(url: String, apiKey: Option[String] = None, timeout: FiniteDuration = 30.seconds)(
      implicit ec: ExecutionContext
  ): AsterClient =
    new AsterClient(
      new java.AsterClient(url, apiKey.orNull, JavaDuration.ofMillis(timeout.toMillis))
    )
}

/** Handle to one collection. */
final class Collection private[scaladsl] (underlying: java.AsterClient#Collection)(implicit
    ec: ExecutionContext
) {
  private def toJava(d: Document): java.Document =
    new java.Document(d.id, d.vector, d.tags.asJava, d.timestamp.map(Long.box).orNull, d.metadata)

  /** Inserts or replaces one document. */
  def upsert(document: Document): Future[Unit] =
    Future(blocking(underlying.upsert(toJava(document))))

  /** Writes many documents in one request (server 1.2.0 or newer). Limited to
    * 16 MiB and 10,000 documents with distinct ids.
    */
  def upsertBatch(documents: Seq[Document]): Future[Unit] =
    Future(blocking(underlying.upsertBatch(documents.map(toJava).asJava)))

  /** The document, or None if there is none. */
  def get(id: String): Future[Option[Document]] = Future(blocking {
    underlying.get(id).toScala.map { d =>
      Document(d.id, d.vector, d.tags.asScala.toSeq, d.metadata, Option(d.timestamp).map(_.longValue))
    }
  })

  def delete(id: String): Future[Unit] = Future(blocking(underlying.delete(id)))

  /** The nearest documents, best first. `efSearch` 0 uses the collection's
    * default; `tags` restricts the search to documents carrying them.
    */
  def search(
      vector: Array[Float],
      topK: Int = 10,
      efSearch: Int = 0,
      tags: Seq[String] = Nil
  ): Future[Seq[Hit]] = Future(blocking {
    underlying
      .search(vector, new java.SearchOptions(topK, efSearch, tags.asJava))
      .asScala
      .map(h => Hit(h.id, h.score))
      .toSeq
  })

  /** Seals recent writes and waits for their index. */
  def flush(): Future[Unit] = Future(blocking(underlying.flush()))

  /** Deletes the collection and its data. */
  def drop(): Future[Unit] = Future(blocking(underlying.drop()))
}
