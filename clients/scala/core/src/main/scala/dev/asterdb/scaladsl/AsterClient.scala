package dev.asterdb.scaladsl

import java.time.{Duration => JavaDuration}
import java.util.concurrent.{CompletableFuture, CompletionException}

import scala.collection.immutable.ArraySeq
import scala.concurrent.duration._
import scala.concurrent.{Future, Promise}
import scala.jdk.CollectionConverters._
import scala.jdk.OptionConverters._

import dev.{asterdb => java}

/** How to start an asynchronous operation in `F`. Lazy effects start it each
  * time they run; a `Future` starts it at once.
  */
trait Effect[F[_]] {
  def async[A](start: () => CompletableFuture[A]): F[A]
}

object Effect {
  implicit val future: Effect[Future] = new Effect[Future] {
    def async[A](start: () => CompletableFuture[A]): Future[A] = {
      val promise = Promise[A]()
      start().whenComplete { (value, error) =>
        error match {
          case null => promise.success(value)
          case e: CompletionException if e.getCause != null => promise.failure(e.getCause)
          case e => promise.failure(e)
        }
      }
      promise.future
    }
  }
}

/** Client for the Aster vector database over the HTTP JSON API.
  *
  * {{{
  * import dev.asterdb.scaladsl._
  *
  * val aster = AsterClient("http://127.0.0.1:8080")
  *
  * for {
  *   products <- aster.createCollection("products", 3)
  *   _        <- products.upsert(Document("sku-1", Seq(0.1f, 0.2f, 0.3f)).tagged("sale"))
  *   hits     <- products.search(Query(Seq(0.1f, 0.2f, 0.3f)).top(5).tagged("sale"))
  * } yield hits
  * }}}
  *
  * This one returns `Future`s. `AsterCats` and `AsterZio`, in their own
  * modules, build the same client for cats-effect and ZIO. Failed requests fail
  * the effect with `dev.asterdb.AsterException`.
  */
final class AsterClient[F[_]] private (underlying: java.AsterClient)(implicit F: Effect[F]) {

  /** Completes when the server answers. */
  def health: F[Unit] = F.async(() => underlying.healthAsync().thenApply(_ => ()))

  /** Creates a collection, or returns the existing one of that name unchanged. */
  def createCollection(
      name: String,
      dimension: Int,
      metric: Metric = Metric.Cosine
  ): F[Collection[F]] = createCollection(name, dimension, metric, Settings())

  /** Creates a collection with settings, or returns the existing one of that
    * name unchanged.
    */
  def createCollection(
      name: String,
      dimension: Int,
      metric: Metric,
      settings: Settings
  ): F[Collection[F]] = F.async { () =>
    val javaMetric = metric match {
      case Metric.Cosine => java.Metric.COSINE
      case Metric.L2 => java.Metric.L2
      case Metric.Dot => java.Metric.DOT
    }
    val builder = underlying.newCollection(name).dimension(dimension).metric(javaMetric)
    settings.hnswM.foreach(builder.hnswM(_))
    settings.hnswEfConstruction.foreach(builder.hnswEfConstruction(_))
    ToJava.changeable(settings, builder)
    builder.createAsync().thenApply(new Collection[F](_))
  }

  /** Describes every collection. */
  def listCollections: F[Seq[CollectionInfo]] =
    F.async(() => underlying.listCollectionsAsync().thenApply(_.asScala.map(FromJava.info).toList))

  /** Totals of the server. */
  def usage: F[Usage] = F.async { () =>
    underlying
      .usageAsync()
      .thenApply(u => Usage(u.collections, u.vectors, u.upserts, u.deletes, u.searches, u.gets))
  }

  /** Flushes every collection, for example before a shutdown. Returns how many. */
  def flushAll: F[Long] = F.async(() => underlying.flushAllAsync().thenApply(_.longValue))

  /** A handle; performs no I/O. */
  def collection(name: String): Collection[F] = new Collection[F](underlying.collection(name))
}

private object ToJava {
  def changeable(settings: Settings, builder: java.SettingsBuilder[_]): Unit = {
    settings.hnswEfSearch.foreach(builder.hnswEfSearch(_))
    settings.maxVectors.foreach(builder.maxVectors(_))
    settings.memoryBudgetBytes.foreach(builder.memoryBudgetBytes(_))
    settings.maxQps.foreach(builder.maxQps(_))
    settings.storageQuotaBytes.foreach(builder.storageQuotaBytes(_))
  }
}

private object FromJava {
  def info(i: java.CollectionInfo): CollectionInfo = {
    // The graph always has links, unless the server does not report settings.
    val reported = i.hnswM > 0
    def int(value: Int) = if (reported) Some(value) else None
    def long(value: Long) = if (reported) Some(value) else None
    CollectionInfo(
      i.name,
      i.dimension,
      i.metric match {
        case java.Metric.COSINE => Metric.Cosine
        case java.Metric.L2 => Metric.L2
        case java.Metric.DOT => Metric.Dot
      },
      Settings(
        int(i.hnswM),
        int(i.hnswEfConstruction),
        int(i.hnswEfSearch),
        long(i.maxVectors),
        long(i.memoryBudgetBytes),
        long(i.maxQps),
        long(i.storageQuotaBytes)
      )
    )
  }
}

object AsterClient {

  /** A client whose operations return `Future`s. Performs no I/O. */
  def apply(
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds
  ): AsterClient[Future] = in[Future](url, apiKey, timeout)

  /** A client for any effect that has an [[Effect]]. Performs no I/O. */
  def in[F[_]: Effect](
      url: String,
      apiKey: Option[String] = None,
      timeout: FiniteDuration = 30.seconds
  ): AsterClient[F] = {
    val builder =
      java.AsterClient.builder().url(url).timeout(JavaDuration.ofMillis(timeout.toMillis))
    new AsterClient[F](apiKey.fold(builder)(builder.apiKey).build())
  }
}

/** Handle to one collection. */
final class Collection[F[_]] private[scaladsl] (underlying: java.Collection)(implicit
    F: Effect[F]
) {
  private def toJava(d: Document): java.Document =
    new java.Document(
      d.id,
      d.vector.toArray,
      d.tags.asJava,
      d.metadata,
      d.timestamp.map(Long.box).orNull
    )

  /** Inserts or replaces one document. */
  def upsert(document: Document): F[Unit] =
    F.async(() => underlying.upsertAsync(toJava(document)).thenApply(_ => ()))

  /** Writes many documents in one request (server 1.2.0 or newer). Limited to
    * 16 MiB and 10,000 documents with distinct ids.
    */
  def upsertAll(documents: Iterable[Document]): F[Unit] = F.async { () =>
    underlying.upsertBatchAsync(documents.map(toJava).toSeq.asJava).thenApply(_ => ())
  }

  /** The document, or None if there is none. */
  def get(id: String): F[Option[Document]] = F.async { () =>
    underlying
      .getAsync(id)
      .thenApply(_.toScala.map { d =>
        Document(
          d.id,
          ArraySeq.unsafeWrapArray(d.vector),
          d.tags.asScala.toList,
          d.metadata,
          Option(d.timestamp).map(_.longValue)
        )
      })
  }

  /** Removes a document. */
  def delete(id: String): F[Unit] =
    F.async(() => underlying.deleteAsync(id).thenApply(_ => ()))

  /** The nearest documents, best first. */
  def search(query: Query): F[Seq[Hit]] = F.async { () =>
    underlying
      .query(query.vector.toArray: _*)
      .topK(query.topK)
      .efSearch(query.efSearch.getOrElse(0))
      .tags(query.tags.asJava)
      .runAsync()
      .thenApply(_.asScala.map(h => Hit(h.id, h.score)).toList)
  }

  /** The configuration. */
  def info: F[CollectionInfo] =
    F.async(() => underlying.infoAsync().thenApply(FromJava.info(_)))

  /** Changes settings of the running collection and returns the new
    * configuration (server 1.6.0 or newer).
    *
    * {{{
    * products.configure(Settings().withMaxVectors(2000000).withHnswEfSearch(128))
    * }}}
    */
  def configure(changes: Settings): F[CollectionInfo] =
    if (changes.hnswM.isEmpty && changes.hnswEfConstruction.isEmpty) F.async { () =>
      val configuration = underlying.configure()
      ToJava.changeable(changes, configuration)
      configuration.applyAsync().thenApply(FromJava.info(_))
    }
    else
      F.async { () =>
        val message = "hnswM and hnswEfConstruction are fixed when a collection is created"
        CompletableFuture.failedFuture(new java.AsterException(0, message, null))
      }

  /** Live numbers. */
  def stats: F[CollectionStats] = F.async { () =>
    underlying
      .statsAsync()
      .thenApply(s =>
        CollectionStats(
          s.vectors,
          s.segments,
          s.bufferedDocuments,
          s.writeMemoryBytes,
          s.compactionBacklog,
          s.mergePending
        )
      )
  }

  /** Merges all segments and reclaims the space of deleted documents. Flush
    * first to include recent ones. Raise the client's timeout for large
    * collections; after a timeout the server still finishes the work.
    */
  def compact: F[Unit] = F.async(() => underlying.compactAsync().thenApply(_ => ()))

  /** Seals recent writes and waits for their index. */
  def flush: F[Unit] = F.async(() => underlying.flushAsync().thenApply(_ => ()))

  /** Deletes the collection and its data. */
  def drop: F[Unit] = F.async(() => underlying.dropAsync().thenApply(_ => ()))
}
